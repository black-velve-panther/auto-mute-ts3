/*
 * Auto-Mute – TeamSpeak 3 Client-Plugin (lokal)
 *
 * Sobald jemand in deinem Channel zu sprechen beginnt, werden alle anderen
 * Teilnehmer im Channel fuer DICH lokal stummgeschaltet. Hoert der Sprecher
 * auf, werden sie nach einer kurzen Nachlaufzeit (Standard 0,5 s) wieder
 * freigegeben. Spricht dann noch jemand, uebernimmt dieser das "Wort".
 *
 * - Es wird nur die temporaere Stummschaltung genutzt (wird nicht in der
 *   TS3-Datenbank gespeichert, verschwindet spaetestens beim Neustart).
 * - Leute, die du schon selbst stumm geschaltet hattest, werden nie
 *   automatisch wieder entstummt.
 * - Andere Teilnehmer merken davon nichts, es betrifft nur deinen Client.
 * - Die Nachlaufzeit faengt kurze Unterbrechungen ab, so dass bei
 *   Funk-Signalen nicht bei jedem Aussetzer Befehle an den Server gehen.
 *   Beim Sprecherwechsel werden nur die Aenderungen gesendet.
 *
 * Sendesperre bei belegtem Kanal (Standard: an):
 * Sendet jemand anderes in deinem Channel, wird DEIN Mikrofon abgeschaltet,
 * bis er aufgehoert hat und die Nachlaufzeit vorbei ist.
 * Sprichst du schon, wenn der andere anfaengt, wirst du nicht abgeschnitten.
 * Ein Mikrofon, das du selbst stumm geschaltet hattest, bleibt stumm.
 *
 * Aufbau: TS3-Ereignisse notieren nur, was passiert ist. Befehle an den
 * Server schickt ausschliesslich ein eigener Hintergrund-Thread, immer in
 * der Reihenfolge, in der entschieden wurde. Die Sperre "lock" schuetzt nur
 * die Daten; waehrend sie gehalten wird, wird TS3 NIE aufgerufen:
 *   1. Lage in TS3 abfragen (ohne Sperre)
 *   2. mit Sperre entscheiden, was sich aendern muss (ergibt einen "Plan")
 *   3. Plan an TS3 senden (ohne Sperre)
 * So kann sich das Plugin nicht mit TS3 gegenseitig blockieren, und Befehle
 * kommen nie in falscher Reihenfolge an.
 *
 * Bedienung: Menue "Plugins -> Auto-Mute", optionale Hotkeys, Chat-Befehl
 * "/automute an|aus|selbst|sperre|nachlauf <ms>|status".
 */

#include "compat.h" /* Windows/Linux */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "teamspeak/public_definitions.h"
#include "teamspeak/public_errors.h"
#include "plugin_definitions.h"
#include "ts3_functions.h"

#define PLUGIN_API_VERSION 26
#define MAX_SERVERS 32
#define MAX_CLIENTS 512
#define MAX_HANG_MS 3000

#define MENU_TOGGLE 1
#define MENU_SELF   2
#define MENU_STATUS 3
#define MENU_LOCK   4

static struct TS3Functions ts3;
static char*            pluginID = NULL;
static CRITICAL_SECTION lock;
static thread_t         worker = NULL;
static volatile LONG    stopWorker = 0;

/* Einstellungen */
static int enabled = 1;    /* Plugin aktiv */
static int selfLocks = 1;  /* Eigene Stimme schaltet die anderen ebenfalls stumm */
static int busyLock = 1;   /* Eigenes Mikrofon sperren, solange jemand anderes sendet */
static int hangMs = 500;   /* Nachlaufzeit nach Sprechende */

typedef struct {
    uint64 sch;                  /* serverConnectionHandlerID, 0 = frei */
    anyID  speaker;              /* aktueller Sprecher, 0 = niemand */
    anyID  muted[MAX_CLIENTS];   /* von uns stummgeschaltete Clients */
    int    mutedCount;
    anyID  talking[MAX_CLIENTS]; /* alle, die gerade sprechen */
    int    talkingCount;
    int    micLockedByUs;        /* wir haben das eigene Mikrofon abgeschaltet */
    int    releasePending;       /* Sprecher hat aufgehoert, Nachlaufzeit laeuft */
    DWORD  releaseAt;
    int    dirty;                /* etwas hat sich geaendert: Hintergrund-Thread soll pruefen */
    int    releaseAllReq;        /* wir haben den Channel gewechselt: alles freigeben */
    int    gone;                 /* Verbindung getrennt: aufraeumen */
    anyID  pendingUnmute[MAX_CLIENTS]; /* haben unseren Channel verlassen, sind noch auf dem Server */
    int    pendingUnmuteCount;
} ServerState;

/* Lage im eigenen Channel, ohne Sperre aus TS3 gelesen */
typedef struct {
    uint64 sch;
    anyID  me;
    uint64 ch;                   /* 0 = keine gueltige Lage */
    anyID  clients[MAX_CLIENTS]; /* andere im eigenen Channel */
    char   isMuted[MAX_CLIENTS]; /* von uns ODER von Hand stumm */
    int    count;
    int    micMuted;
} View;

/* Was an TS3 gesendet werden soll */
typedef struct {
    uint64 sch;
    anyID  mute[MAX_CLIENTS + 1];
    int    nMute;
    anyID  unmute[MAX_CLIENTS + 1];
    int    nUnmute;
    int    mic; /* -1 = nichts, 0 = freigeben, 1 = sperren */
} Plan;

static ServerState servers[MAX_SERVERS];

/* ------------------------------------------------------------------ */
/* Hilfsfunktionen                                                    */
/* ------------------------------------------------------------------ */

static int listContains(const anyID* list, int count, anyID id)
{
    int i;
    for (i = 0; i < count; i++) if (list[i] == id) return 1;
    return 0;
}

static void listAdd(anyID* list, int* count, anyID id)
{
    if (*count < MAX_CLIENTS - 1 && !listContains(list, *count, id)) list[(*count)++] = id;
}

static void listRemove(anyID* list, int* count, anyID id)
{
    int i;
    for (i = 0; i < *count; i++) {
        if (list[i] == id) { list[i] = list[--(*count)]; return; }
    }
}

static int ticksReached(DWORD now, DWORD at) { return (int)(now - at) >= 0; }

static ServerState* getState(uint64 sch, int create)
{
    int i;
    if (!sch) return NULL;
    for (i = 0; i < MAX_SERVERS; i++)
        if (servers[i].sch == sch) return &servers[i];
    if (!create) return NULL;
    for (i = 0; i < MAX_SERVERS; i++) {
        if (servers[i].sch == 0) {
            memset(&servers[i], 0, sizeof(ServerState));
            servers[i].sch = sch;
            return &servers[i];
        }
    }
    return NULL;
}

static void say(const char* msg)
{
    char buf[300];
    snprintf(buf, sizeof(buf), "[color=#3a7bd5][b]Auto-Mute:[/b][/color] %s", msg);
    ts3.printMessageToCurrentTab(buf);
}

static void planInit(Plan* p, uint64 sch)
{
    p->sch = sch;
    p->nMute = p->nUnmute = 0;
    p->mic = -1;
}

/* ------------------------------------------------------------------ */
/* Schritt 1 und 3: TS3 lesen / schreiben (immer OHNE Sperre)         */
/* ------------------------------------------------------------------ */

static void gather(uint64 sch, View* v)
{
    anyID* list = NULL;
    int    i;
    v->sch = sch;
    v->me = 0;
    v->ch = 0;
    v->count = 0;
    v->micMuted = 0;
    if (!sch || ts3.getClientID(sch, &v->me) != ERROR_ok || !v->me) return;
    if (ts3.getChannelOfClient(sch, v->me, &v->ch) != ERROR_ok) { v->ch = 0; return; }
    if (!v->ch) return;
    ts3.getClientSelfVariableAsInt(sch, CLIENT_INPUT_MUTED, &v->micMuted);
    if (ts3.getChannelClientList(sch, v->ch, &list) != ERROR_ok || !list) return;
    for (i = 0; list[i] && v->count < MAX_CLIENTS - 1; i++) {
        int m = 0;
        if (list[i] == v->me) continue;
        ts3.getClientVariableAsInt(sch, list[i], CLIENT_IS_MUTED, &m);
        v->clients[v->count] = list[i];
        v->isMuted[v->count] = (char)(m != 0);
        v->count++;
    }
    ts3.freeMemory(list);
}

static void runPlan(Plan* p)
{
    if (!p->sch) return;
    /* erst stummschalten, dann freigeben: beim Wechsel hoert man nie zwei gleichzeitig */
    if (p->nMute) { p->mute[p->nMute] = 0; ts3.requestMuteClientsTemporary(p->sch, p->mute, NULL); }
    if (p->nUnmute) { p->unmute[p->nUnmute] = 0; ts3.requestUnmuteClientsTemporary(p->sch, p->unmute, NULL); }
    if (p->mic >= 0) {
        ts3.setClientSelfVariableAsInt(p->sch, CLIENT_INPUT_MUTED, p->mic);
        ts3.flushClientSelfUpdates(p->sch, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Schritt 2: entscheiden (immer MIT Sperre, ohne TS3-Aufrufe)        */
/* ------------------------------------------------------------------ */

static int viewIndex(const View* v, anyID id)
{
    int i;
    for (i = 0; i < v->count; i++) if (v->clients[i] == id) return i;
    return -1;
}

static int eligible(const View* v, anyID id)
{
    if (!id) return 0;
    if (id == v->me) return selfLocks;
    return viewIndex(v, id) >= 0;
}

/* Bringt den Zustand eines Servers in Ordnung und schreibt die noetigen Befehle in den Plan */
static void reconcile(ServerState* st, const View* v, Plan* p, DWORD now)
{
    anyID want[MAX_CLIENTS];
    int   nWant = 0, i, othersTalking = 0, meTalking = 0;

    if (!v->ch) return; /* Lage unklar: lieber nichts aendern */

    /* Wer nicht mehr in unserem Channel ist, spricht hier nicht */
    for (i = st->talkingCount - 1; i >= 0; i--)
        if (st->talking[i] != v->me && viewIndex(v, st->talking[i]) < 0) listRemove(st->talking, &st->talkingCount, st->talking[i]);
    /* Wer den Channel verlassen hat, wurde schon beim Verlassen behandelt */
    for (i = st->mutedCount - 1; i >= 0; i--)
        if (viewIndex(v, st->muted[i]) < 0) listRemove(st->muted, &st->mutedCount, st->muted[i]);

    if (!enabled) {
        st->speaker = 0;
        st->releasePending = 0;
    } else {
        if (st->speaker && !eligible(v, st->speaker)) { st->speaker = 0; st->releasePending = 0; }
        if (st->releasePending) {
            anyID other = 0;
            for (i = 0; i < st->talkingCount && !other; i++)
                if (st->talking[i] != st->speaker && eligible(v, st->talking[i])) other = st->talking[i];
            if (other) { st->speaker = other; st->releasePending = 0; }  /* direkter Wechsel */
            else if (ticksReached(now, st->releaseAt)) { st->speaker = 0; st->releasePending = 0; }
        }
        if (!st->speaker)
            for (i = 0; i < st->talkingCount && !st->speaker; i++)
                if (eligible(v, st->talking[i])) st->speaker = st->talking[i];
    }

    /* Wer soll stumm sein? Alle ausser Sprecher und dir, nicht die von Hand Stummgeschalteten */
    if (st->speaker) {
        for (i = 0; i < v->count; i++) {
            anyID c = v->clients[i];
            int   ours = listContains(st->muted, st->mutedCount, c);
            if (c == st->speaker) continue;
            if (v->isMuted[i] && !ours) continue;
            want[nWant++] = c;
        }
    }
    for (i = 0; i < nWant; i++)
        if (!listContains(st->muted, st->mutedCount, want[i])) {
            p->mute[p->nMute++] = want[i];
            listAdd(st->muted, &st->mutedCount, want[i]);
        }
    for (i = st->mutedCount - 1; i >= 0; i--)
        if (!listContains(want, nWant, st->muted[i])) {
            p->unmute[p->nUnmute++] = st->muted[i];
            listRemove(st->muted, &st->mutedCount, st->muted[i]);
        }

    /* Sendesperre */
    for (i = 0; i < st->talkingCount; i++) {
        if (st->talking[i] == v->me) meTalking = 1;
        else othersTalking = 1;
    }
    if (st->releasePending && st->speaker && st->speaker != v->me) othersTalking = 1;
    if (enabled && busyLock && othersTalking) { /* "aus" schaltet auch die Sendesperre ab */
        if (!st->micLockedByUs && !meTalking && !v->micMuted) {
            st->micLockedByUs = 1;
            p->mic = 1;
        }
    } else if (st->micLockedByUs) {
        st->micLockedByUs = 0;
        p->mic = 0;
    }
}

/* Alles freigeben, was wir auf diesem Server angefasst haben (ohne Lage aus TS3) */
static void releaseAllInto(ServerState* st, Plan* p)
{
    int i;
    for (i = 0; i < st->mutedCount; i++) p->unmute[p->nUnmute++] = st->muted[i];
    st->mutedCount = 0;
    st->speaker = 0;
    st->releasePending = 0;
    if (st->micLockedByUs) { st->micLockedByUs = 0; p->mic = 0; }
}

/* Uebernimmt notierte Freigaben in den Plan (mit Sperre) */
static void takeRequests(ServerState* st, Plan* p)
{
    int i;
    if (st->releaseAllReq) {
        releaseAllInto(st, p);
        st->talkingCount = 0;
        st->releaseAllReq = 0;
    }
    for (i = 0; i < st->pendingUnmuteCount && p->nUnmute < MAX_CLIENTS; i++)
        if (!listContains(p->unmute, p->nUnmute, st->pendingUnmute[i])) p->unmute[p->nUnmute++] = st->pendingUnmute[i];
    st->pendingUnmuteCount = 0;
}

/* Lage holen, entscheiden, senden – fuer einen Server. Nur der Hintergrund-Thread
 * (und ts3plugin_shutdown, nachdem er beendet ist) ruft das auf. */
static void refresh(uint64 sch)
{
    /* View und Plan sind gross: nicht auf den Stack */
    View*        view = (View*)malloc(sizeof(View));
    Plan*        plan = (Plan*)malloc(sizeof(Plan));
    ServerState* st;
    int          gone;
    if (!view || !plan) { free(view); free(plan); return; }

    EnterCriticalSection(&lock);
    st = getState(sch, 0);
    if (st) st->dirty = 0; /* was ab jetzt passiert, loest einen weiteren Durchlauf aus */
    gone = st ? st->gone : 1;
    LeaveCriticalSection(&lock);

    gather(gone ? 0 : sch, view);
    planInit(plan, sch);

    EnterCriticalSection(&lock);
    st = getState(sch, 0);
    if (st) {
        if (st->gone) {
            if (st->micLockedByUs) plan->mic = 0; /* damit das Mikro beim naechsten Verbinden nicht stumm bleibt */
            memset(st, 0, sizeof(ServerState));
        } else {
            takeRequests(st, plan);
            reconcile(st, view, plan, GetTickCount());
        }
    }
    LeaveCriticalSection(&lock);
    runPlan(plan);
    free(view);
    free(plan);
}

static void markAllDirty(void)
{
    int i;
    for (i = 0; i < MAX_SERVERS; i++) if (servers[i].sch) servers[i].dirty = 1;
}

/* Hintergrund-Thread: der einzige, der Befehle an TS3 schickt */
THREAD_FUNC(watcher)
{
    (void)arg;
    while (!atomicGet(&stopWorker)) {
        uint64 due[MAX_SERVERS];
        int    i, n = 0;
        DWORD  now;
        Sleep(10);
        now = GetTickCount();
        EnterCriticalSection(&lock);
        for (i = 0; i < MAX_SERVERS; i++) {
            ServerState* s = &servers[i];
            if (s->sch && (s->dirty || s->gone || s->releaseAllReq || s->pendingUnmuteCount || (s->releasePending && ticksReached(now, s->releaseAt))))
                due[n++] = s->sch;
        }
        LeaveCriticalSection(&lock);
        for (i = 0; i < n; i++) refresh(due[i]);
    }
    THREAD_RETURN;
}

/* ------------------------------------------------------------------ */
/* Einstellungen speichern / laden                                    */
/* ------------------------------------------------------------------ */

static void settingsPath(char* out, size_t len)
{
    char cfg[MAX_PATH];
    cfg[0] = 0;
    ts3.getConfigPath(cfg, sizeof(cfg));
    snprintf(out, len, "%splugins" PATH_SEP "auto_mute.ini", cfg);
}

static void loadSettings(void)
{
    char  path[MAX_PATH + 64], line[128];
    FILE* f;
    settingsPath(path, sizeof(path));
    f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "enabled=%d", &v) == 1) enabled = v ? 1 : 0;
        else if (sscanf(line, "self=%d", &v) == 1) selfLocks = v ? 1 : 0;
        else if (sscanf(line, "lock=%d", &v) == 1) busyLock = v ? 1 : 0;
        else if (sscanf(line, "hang=%d", &v) == 1 && v >= 0 && v <= MAX_HANG_MS) hangMs = v;
    }
    fclose(f);
}

/* Einstellungen werden immer im TS3-Thread geaendert; gespeichert ohne Sperre */
static void saveSettings(void)
{
    char  path[MAX_PATH + 64];
    FILE* f;
    settingsPath(path, sizeof(path));
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "enabled=%d\nself=%d\nlock=%d\nhang=%d\n", enabled, selfLocks, busyLock, hangMs);
    fclose(f);
}

static void printStatus(void)
{
    char buf[280];
    snprintf(buf, sizeof(buf),
             "ist [b]%s[/b] - eigene Stimme schaltet andere stumm: [b]%s[/b] - Sendesperre bei belegtem Kanal: [b]%s[/b] - Nachlaufzeit: [b]%d ms[/b]",
             enabled ? "AN" : "AUS", selfLocks ? "ja" : "nein", busyLock ? "an" : "aus", hangMs);
    say(buf);
}

/* Setzt eine Einstellung; der Hintergrund-Thread wendet sie auf alle Server an */
static void setOption(int* option, int value)
{
    EnterCriticalSection(&lock);
    *option = value;
    markAllDirty();
    LeaveCriticalSection(&lock);
    saveSettings();
    printStatus();
}

static void setEnabled(int on) { setOption(&enabled, on); }
static void setSelf(int on) { setOption(&selfLocks, on); }
static void setBusyLock(int on) { setOption(&busyLock, on); }

/* ------------------------------------------------------------------ */
/* Pflichtfunktionen                                                  */
/* ------------------------------------------------------------------ */

EXPORT const char* ts3plugin_name(void) { return "Auto-Mute"; }
EXPORT const char* ts3plugin_version(void) { return "1.3"; }
EXPORT int         ts3plugin_apiVersion(void) { return PLUGIN_API_VERSION; }
EXPORT const char* ts3plugin_author(void) { return "13DMIX90 & AI Claude"; }
EXPORT const char* ts3plugin_description(void)
{
    return "Wenn jemand im Channel spricht, werden alle anderen fuer dich lokal stummgeschaltet. "
           "Sendesperre: solange ein anderer sendet, ist dein Mikrofon aus. "
           "Steuerung ueber Plugins-Menue, Hotkey oder /automute an|aus|selbst|sperre|nachlauf <ms>|status.";
}

EXPORT void ts3plugin_setFunctionPointers(const struct TS3Functions funcs) { ts3 = funcs; }

EXPORT int ts3plugin_init(void)
{
    InitializeCriticalSection(&lock);
    memset(servers, 0, sizeof(servers));
    loadSettings();
    atomicSet(&stopWorker, 0);
    worker = threadStart(watcher);
    return 0;
}

EXPORT void ts3plugin_shutdown(void)
{
    int   i;
    Plan* plan = (Plan*)malloc(sizeof(Plan));
    atomicSet(&stopWorker, 1);
    threadJoin(worker); /* danach sendet nur noch dieser Thread */
    worker = NULL;
    for (i = 0; i < MAX_SERVERS && plan; i++) {
        EnterCriticalSection(&lock);
        planInit(plan, servers[i].sch);
        if (servers[i].sch) {
            takeRequests(&servers[i], plan);
            releaseAllInto(&servers[i], plan);
        }
        LeaveCriticalSection(&lock);
        runPlan(plan);
    }
    free(plan);
    DeleteCriticalSection(&lock);
    if (pluginID) { free(pluginID); pluginID = NULL; }
}

/* ------------------------------------------------------------------ */
/* Optionale Funktionen: Menue, Hotkeys, Chat-Befehl                  */
/* ------------------------------------------------------------------ */

EXPORT int ts3plugin_requestAutoload(void) { return 1; }

EXPORT void ts3plugin_registerPluginID(const char* id)
{
    size_t sz = strlen(id) + 1;
    pluginID = (char*)malloc(sz);
    if (pluginID) memcpy(pluginID, id, sz);
}

EXPORT void ts3plugin_freeMemory(void* data) { free(data); }

static struct PluginMenuItem* menuItem(int id, const char* text)
{
    struct PluginMenuItem* m = (struct PluginMenuItem*)calloc(1, sizeof(struct PluginMenuItem));
    m->type = PLUGIN_MENU_TYPE_GLOBAL;
    m->id = id;
    strncpy(m->text, text, PLUGIN_MENU_BUFSZ - 1);
    m->icon[0] = 0;
    return m;
}

EXPORT void ts3plugin_initMenus(struct PluginMenuItem*** menuItems, char** menuIcon)
{
    *menuItems = (struct PluginMenuItem**)malloc(5 * sizeof(struct PluginMenuItem*));
    (*menuItems)[0] = menuItem(MENU_TOGGLE, "Auto-Mute an/aus");
    (*menuItems)[1] = menuItem(MENU_SELF, "Eigene Stimme schaltet andere stumm an/aus");
    (*menuItems)[2] = menuItem(MENU_LOCK, "Sendesperre bei belegtem Kanal an/aus");
    (*menuItems)[3] = menuItem(MENU_STATUS, "Status anzeigen");
    (*menuItems)[4] = NULL;
    *menuIcon = NULL;
}

EXPORT void ts3plugin_onMenuItemEvent(uint64 sch, enum PluginMenuType type, int menuItemID, uint64 selectedItemID)
{
    (void)sch; (void)type; (void)selectedItemID;
    if (menuItemID == MENU_TOGGLE) setEnabled(!enabled);
    else if (menuItemID == MENU_SELF) setSelf(!selfLocks);
    else if (menuItemID == MENU_LOCK) setBusyLock(!busyLock);
    else if (menuItemID == MENU_STATUS) printStatus();
}

static struct PluginHotkey* hotkey(const char* keyword, const char* desc)
{
    struct PluginHotkey* h = (struct PluginHotkey*)calloc(1, sizeof(struct PluginHotkey));
    strncpy(h->keyword, keyword, PLUGIN_HOTKEY_BUFSZ - 1);
    strncpy(h->description, desc, PLUGIN_HOTKEY_BUFSZ - 1);
    return h;
}

EXPORT void ts3plugin_initHotkeys(struct PluginHotkey*** hotkeys)
{
    *hotkeys = (struct PluginHotkey**)malloc(4 * sizeof(struct PluginHotkey*));
    (*hotkeys)[0] = hotkey("automute_toggle", "Auto-Mute an/aus");
    (*hotkeys)[1] = hotkey("automute_self", "Eigene Stimme schaltet andere stumm an/aus");
    (*hotkeys)[2] = hotkey("automute_lock", "Sendesperre bei belegtem Kanal an/aus");
    (*hotkeys)[3] = NULL;
}

EXPORT void ts3plugin_onHotkeyEvent(const char* keyword)
{
    if (strcmp(keyword, "automute_toggle") == 0) setEnabled(!enabled);
    else if (strcmp(keyword, "automute_self") == 0) setSelf(!selfLocks);
    else if (strcmp(keyword, "automute_lock") == 0) setBusyLock(!busyLock);
}

EXPORT const char* ts3plugin_commandKeyword(void) { return "automute"; }

EXPORT int ts3plugin_processCommand(uint64 sch, const char* command)
{
    int v;
    (void)sch;
    if (strcmp(command, "an") == 0 || strcmp(command, "on") == 0) setEnabled(1);
    else if (strcmp(command, "aus") == 0 || strcmp(command, "off") == 0) setEnabled(0);
    else if (strcmp(command, "selbst") == 0 || strcmp(command, "self") == 0) setSelf(!selfLocks);
    else if (strcmp(command, "sperre") == 0 || strcmp(command, "lock") == 0) setBusyLock(!busyLock);
    else if (sscanf(command, "nachlauf %d", &v) == 1 && v >= 0 && v <= MAX_HANG_MS) setOption(&hangMs, v);
    else if (strcmp(command, "status") == 0) printStatus();
    else say("Befehle: /automute an | aus | selbst | sperre | nachlauf <0-3000 ms> | status");
    return 0;
}

/* ------------------------------------------------------------------ */
/* TS3-Ereignisse                                                     */
/* ------------------------------------------------------------------ */

EXPORT void ts3plugin_onTalkStatusChangeEvent(uint64 sch, int status, int isReceivedWhisper, anyID clientID)
{
    ServerState* st;
    if (isReceivedWhisper) return; /* Fluestern ignorieren */
    EnterCriticalSection(&lock);
    st = getState(sch, 1);
    if (st) {
        if (status == STATUS_TALKING) {
            listAdd(st->talking, &st->talkingCount, clientID);
            if (clientID == st->speaker) st->releasePending = 0; /* spricht weiter: Aussetzer */
        } else {
            listRemove(st->talking, &st->talkingCount, clientID);
            if (clientID == st->speaker && !st->releasePending) {
                if (hangMs > 0) {
                    st->releasePending = 1;
                    st->releaseAt = GetTickCount() + (DWORD)hangMs;
                } else st->speaker = 0;
            }
        }
        st->dirty = 1; /* der Hintergrund-Thread entscheidet und sendet */
    }
    LeaveCriticalSection(&lock);
}

/* Gemeinsame Behandlung aller "Client hat Channel gewechselt / Server verlassen" Ereignisse */
static void clientMoved(uint64 sch, anyID clientID, uint64 newChannelID)
{
    ServerState* st;
    anyID        me = 0;
    uint64       mine = 0;
    /* Lage ohne Sperre lesen */
    if (ts3.getClientID(sch, &me) == ERROR_ok && me) ts3.getChannelOfClient(sch, me, &mine);

    EnterCriticalSection(&lock);
    st = getState(sch, 0);
    if (st && me) {
        if (clientID == me) {
            st->releaseAllReq = 1; /* wir selbst haben den Channel gewechselt -> alles freigeben */
        } else if (newChannelID != mine) {
            /* Client hat unseren Channel verlassen */
            listRemove(st->talking, &st->talkingCount, clientID);
            if (listContains(st->muted, st->mutedCount, clientID)) {
                if (newChannelID != 0) listAdd(st->pendingUnmute, &st->pendingUnmuteCount, clientID); /* noch auf dem Server */
                listRemove(st->muted, &st->mutedCount, clientID);
            }
            if (clientID == st->speaker) { st->speaker = 0; st->releasePending = 0; }
        }
        /* Neue im Channel werden vom Hintergrund-Thread stummgeschaltet, falls gerade jemand spricht */
        st->dirty = 1;
    }
    LeaveCriticalSection(&lock);
}
EXPORT void ts3plugin_onClientMoveEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, const char* moveMessage)
{
    (void)oldChannelID; (void)visibility; (void)moveMessage;
    clientMoved(sch, clientID, newChannelID);
}

EXPORT void ts3plugin_onClientMoveTimeoutEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, const char* timeoutMessage)
{
    (void)oldChannelID; (void)visibility; (void)timeoutMessage;
    clientMoved(sch, clientID, newChannelID);
}

EXPORT void ts3plugin_onClientMoveMovedEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, anyID moverID, const char* moverName,
                                             const char* moverUniqueIdentifier, const char* moveMessage)
{
    (void)oldChannelID; (void)visibility; (void)moverID; (void)moverName; (void)moverUniqueIdentifier; (void)moveMessage;
    clientMoved(sch, clientID, newChannelID);
}

EXPORT void ts3plugin_onClientKickFromChannelEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, anyID kickerID, const char* kickerName,
                                                   const char* kickerUniqueIdentifier, const char* kickMessage)
{
    (void)oldChannelID; (void)visibility; (void)kickerID; (void)kickerName; (void)kickerUniqueIdentifier; (void)kickMessage;
    clientMoved(sch, clientID, newChannelID);
}

EXPORT void ts3plugin_onClientKickFromServerEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, anyID kickerID, const char* kickerName,
                                                  const char* kickerUniqueIdentifier, const char* kickMessage)
{
    (void)oldChannelID; (void)visibility; (void)kickerID; (void)kickerName; (void)kickerUniqueIdentifier; (void)kickMessage;
    clientMoved(sch, clientID, newChannelID);
}

EXPORT void ts3plugin_onConnectStatusChangeEvent(uint64 sch, int newStatus, unsigned int errorNumber)
{
    ServerState* st;
    (void)errorNumber;
    if (newStatus != STATUS_DISCONNECTED) return;
    EnterCriticalSection(&lock);
    st = getState(sch, 0);
    if (st) st->gone = 1; /* Hintergrund-Thread gibt das Mikro frei und verwirft den Zustand */
    LeaveCriticalSection(&lock);
}