/*
 * Auto-Mute Admin – TeamSpeak 3 Client-Plugin (serverweit, braucht Rechte)
 *
 * Laeuft auf dem Client eines Admins/Moderators, der im Channel sitzt.
 * Voraussetzung: Der Channel ist moderiert ("Needed Talk Power" hoeher als
 * die Talk Power der normalen Teilnehmer).
 *
 * Ablauf:
 *   - "Start": alle im Channel bekommen das Sprecher-Recht (Talker-Flag).
 *     Das Plugin merkt sich, wer es vorher schon hatte.
 *   - Faengt jemand an zu sprechen, wird allen ANDEREN das Sprecher-Recht
 *     entzogen -> der Server laesst ihre Stimme nicht mehr durch.
 *   - Hoert der Sprecher auf, bekommen alle nach einer kurzen Nachlaufzeit
 *     (Standard 0,5 s) das Recht zurueck, ebenso nach der max. Sprechzeit.
 *   - "Stop" / Channelwechsel / TS3 beenden: Der Zustand von VOR dem Start
 *     wird wiederhergestellt. Wer das Recht erst vom Plugin bekam, verliert es.
 *   - Bricht die Verbindung ab oder wird TS3 beendet, merkt sich das Plugin
 *     die Wiederherstellung in einer Datei und holt sie beim naechsten
 *     Verbinden mit demselben Server nach (hoechstens 12 Stunden spaeter,
 *     nur fuer Leute, die dann noch im selben Channel sind).
 *
 * Clients, deren eigene Talk Power fuer den Channel ohnehin reicht
 * (z. B. andere Admins), koennen nicht gesperrt werden und werden ignoriert.
 *
 * Aufbau wie beim lokalen Plugin: TS3-Ereignisse notieren nur, was passiert
 * ist. Befehle an den Server schickt ausschliesslich der Hintergrund-Thread,
 * in fester Reihenfolge. Die Sperre "lock" schuetzt nur Daten; waehrenddessen
 * wird TS3 nie aufgerufen (Lage holen -> entscheiden -> senden).
 *
 * Bedienung: Menue "Plugins -> Auto-Mute Admin", Hotkey oder Chat-Befehl
 *   /amadmin start | stop | status | zeit <Sekunden> | nachlauf <ms> | selbst
 */

#include "compat.h" /* Windows/Linux */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "teamspeak/public_definitions.h"
#include "teamspeak/public_rare_definitions.h"
#include "teamspeak/public_errors.h"
#include "plugin_definitions.h"
#include "ts3_functions.h"

#define PLUGIN_API_VERSION 26
#define MAX_CLIENTS 512
#define UID_LEN 64
#define RC_RING 256
#define RC_LEN 64
#define MAX_HANG_MS 3000
#define RESTORE_MAX_AGE (12 * 3600)

#define MENU_START  1
#define MENU_STOP   2
#define MENU_SELF   3
#define MENU_STATUS 4

static struct TS3Functions ts3;
static char*            pluginID = NULL;
static CRITICAL_SECTION lock; /* schuetzt nur Daten; waehrenddessen NIE ts3.* aufrufen */
static thread_t         worker = NULL;
static volatile LONG    stopWorker = 0;

/* Einstellungen */
static int maxTalkSeconds = 30; /* 0 = unbegrenzt */
static int selfLocks = 1;       /* Eigene Stimme sperrt die anderen ebenfalls */
static int hangMs = 500;        /* Nachlaufzeit nach Sprechende */

typedef struct {
    anyID id;
    char  uid[UID_LEN];
} Entry;

/* Zustand (ein Channel auf einem Server gleichzeitig) */
static int    armed = 0;
static uint64 armedSch = 0;
static uint64 armedChannel = 0;
static char   armedServerUid[UID_LEN];
static anyID  speaker = 0;
static DWORD  speakerSince = 0;
static anyID  ignoreUntilSilent = 0;     /* hat max. Sprechzeit ueberschritten */
static int    releasePending = 0;
static DWORD  releaseAt = 0;
static anyID  talking[MAX_CLIENTS];
static int    talkingCount = 0;
static Entry  revoked[MAX_CLIENTS];      /* von uns entzogen */
static int    revokedCount = 0;
static Entry  granted[MAX_CLIENTS];      /* hatten das Recht vorher NICHT, haben es von uns */
static int    grantedCount = 0;
static int    permissionWarned = 0;
static int    otherErrorWarned = 0;
static int    dirty = 0;                 /* etwas hat sich geaendert: Hintergrund-Thread soll pruefen */
static int    disarmReq = 0;             /* Stop angefordert */
static char   disarmReason[200];

static int isActive(void) { return armed && !disarmReq; } /* mit Sperre aufrufen */

/* Ring-Puffer unserer Return-Codes, um Server-Fehler zuzuordnen */
static char          rcRing[RC_RING][RC_LEN];
static volatile LONG rcPos = 0;

/* Lage im bewachten Channel, ohne Sperre aus TS3 gelesen */
typedef struct {
    anyID  me;
    uint64 myCh;
    int    needed;                  /* Needed Talk Power des Channels */
    int    count;
    anyID  ids[MAX_CLIENTS];        /* andere im bewachten Channel */
    char   immune[MAX_CLIENTS];     /* eigene Talk Power reicht ohnehin */
    char   isTalker[MAX_CLIENTS];
    char   uid[MAX_CLIENTS][UID_LEN];
} View;

/* Was an TS3 gesendet werden soll */
typedef struct {
    uint64 sch;
    anyID  on[MAX_CLIENTS];
    int    nOn;
    anyID  off[MAX_CLIENTS];
    int    nOff;
    char   msg[2][400];
    int    nMsg;
    int    saveRestore; /* Wiederherstellung in Datei merken */
} Plan;

/* ------------------------------------------------------------------ */
/* Hilfsfunktionen                                                    */
/* ------------------------------------------------------------------ */

static int idIn(const anyID* list, int count, anyID id)
{
    int i;
    for (i = 0; i < count; i++) if (list[i] == id) return 1;
    return 0;
}

static void idAdd(anyID* list, int* count, anyID id)
{
    if (*count < MAX_CLIENTS && !idIn(list, *count, id)) list[(*count)++] = id;
}

static void idRemove(anyID* list, int* count, anyID id)
{
    int i;
    for (i = 0; i < *count; i++)
        if (list[i] == id) { list[i] = list[--(*count)]; return; }
}

static int entryIndex(const Entry* list, int count, anyID id)
{
    int i;
    for (i = 0; i < count; i++) if (list[i].id == id) return i;
    return -1;
}

static void entryAdd(Entry* list, int* count, anyID id, const char* uid)
{
    if (*count >= MAX_CLIENTS || entryIndex(list, *count, id) >= 0) return;
    list[*count].id = id;
    strncpy(list[*count].uid, uid ? uid : "", UID_LEN - 1);
    list[*count].uid[UID_LEN - 1] = 0;
    (*count)++;
}

static void entryRemove(Entry* list, int* count, anyID id)
{
    int i = entryIndex(list, *count, id);
    if (i >= 0) list[i] = list[--(*count)];
}

static int ticksReached(DWORD now, DWORD at) { return (int)(now - at) >= 0; }

static void say(const char* msg)
{
    char buf[480];
    snprintf(buf, sizeof(buf), "[color=#d5533a][b]Auto-Mute Admin:[/b][/color] %s", msg);
    ts3.printMessageToCurrentTab(buf);
}

static void planInit(Plan* p, uint64 sch)
{
    p->sch = sch;
    p->nOn = p->nOff = p->nMsg = 0;
    p->saveRestore = 0;
}

static void planMsg(Plan* p, const char* m)
{
    if (p->nMsg < 2) { strncpy(p->msg[p->nMsg], m, sizeof(p->msg[0]) - 1); p->msg[p->nMsg][sizeof(p->msg[0]) - 1] = 0; p->nMsg++; }
}

static void planTalker(Plan* p, anyID id, int on)
{
    if (on) idAdd(p->on, &p->nOn, id);
    else idAdd(p->off, &p->nOff, id);
}

static int isOurReturnCode(const char* rc)
{
    int i;
    if (!rc || !rc[0]) return 0;
    for (i = 0; i < RC_RING; i++)
        if (rcRing[i][0] && strcmp(rcRing[i], rc) == 0) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* TS3 lesen / schreiben (immer OHNE Sperre)                          */
/* ------------------------------------------------------------------ */

static void gather(uint64 sch, uint64 ch, View* v)
{
    anyID* list = NULL;
    int    i;
    v->me = 0;
    v->myCh = 0;
    v->needed = 0;
    v->count = 0;
    if (!sch || ts3.getClientID(sch, &v->me) != ERROR_ok || !v->me) return;
    if (ts3.getChannelOfClient(sch, v->me, &v->myCh) != ERROR_ok) v->myCh = 0;
    if (!ch) ch = v->myCh;
    if (!ch) return;
    ts3.getChannelVariableAsInt(sch, ch, CHANNEL_NEEDED_TALK_POWER, &v->needed);
    if (ts3.getChannelClientList(sch, ch, &list) != ERROR_ok || !list) return;
    for (i = 0; list[i] && v->count < MAX_CLIENTS; i++) {
        int   tp = 0, talker = 0, n = v->count;
        char* uid = NULL;
        if (list[i] == v->me) continue;
        ts3.getClientVariableAsInt(sch, list[i], CLIENT_TALK_POWER, &tp);
        ts3.getClientVariableAsInt(sch, list[i], CLIENT_IS_TALKER, &talker);
        v->ids[n] = list[i];
        v->immune[n] = (char)(tp >= v->needed);
        v->isTalker[n] = (char)(talker != 0);
        v->uid[n][0] = 0;
        if (ts3.getClientVariableAsString(sch, list[i], CLIENT_UNIQUE_IDENTIFIER, &uid) == ERROR_ok && uid) {
            strncpy(v->uid[n], uid, UID_LEN - 1);
            v->uid[n][UID_LEN - 1] = 0;
            ts3.freeMemory(uid);
        }
        v->count++;
    }
    ts3.freeMemory(list);
}

static void setTalker(uint64 sch, anyID clid, int on)
{
    const char* rc = NULL;
    if (pluginID) {
        LONG  pos = atomicInc(&rcPos);
        char* slot = rcRing[(unsigned long)pos % RC_RING];
        ts3.createReturnCode(pluginID, slot, RC_LEN);
        rc = slot;
    }
    ts3.requestClientSetIsTalker(sch, clid, on, rc);
}

static void saveRestoreFile(void); /* weiter unten */

static void runPlan(Plan* p)
{
    int i;
    /* erst entziehen, dann geben: beim Wechsel sprechen nie zwei gleichzeitig */
    for (i = 0; i < p->nOff; i++) setTalker(p->sch, p->off[i], 0);
    for (i = 0; i < p->nOn; i++) setTalker(p->sch, p->on[i], 1);
    for (i = 0; i < p->nMsg; i++) say(p->msg[i]);
    if (p->saveRestore) saveRestoreFile();
}

/* ------------------------------------------------------------------ */
/* Entscheiden (immer MIT Sperre, ohne TS3-Aufrufe)                   */
/* ------------------------------------------------------------------ */

static int viewIndex(const View* v, anyID id)
{
    int i;
    for (i = 0; i < v->count; i++) if (v->ids[i] == id) return i;
    return -1;
}

static int eligible(const View* v, anyID id)
{
    if (!id || id == ignoreUntilSilent) return 0;
    if (id == v->me) return selfLocks;
    return viewIndex(v, id) >= 0;
}

/* Alles auf den Stand von vor dem Start zuruecksetzen */
static void restoreInto(Plan* p)
{
    int i;
    for (i = 0; i < revokedCount; i++)
        if (entryIndex(granted, grantedCount, revoked[i].id) < 0) planTalker(p, revoked[i].id, 1); /* hatte es vorher */
    for (i = 0; i < grantedCount; i++)
        if (entryIndex(revoked, revokedCount, granted[i].id) < 0) planTalker(p, granted[i].id, 0); /* hatte es vorher nicht */
}

static void disarmInto(Plan* p, const char* reason)
{
    if (!armed) return;
    restoreInto(p);
    armed = 0;
    speaker = 0;
    releasePending = 0;
    ignoreUntilSilent = 0;
    revokedCount = grantedCount = talkingCount = 0;
    if (reason) planMsg(p, reason);
}

static void reconcile(const View* v, Plan* p, DWORD now)
{
    int i;
    if (!armed || !v->me) return;

    if (v->myCh != armedChannel) {
        disarmInto(p, "du hast den Channel verlassen - gestoppt, Sprecher-Rechte wie vor dem Start.");
        return;
    }

    /* Wer den Channel verlassen hat: Talker-Flag gilt nur im Channel, nichts zurueckzugeben */
    for (i = revokedCount - 1; i >= 0; i--)
        if (viewIndex(v, revoked[i].id) < 0) entryRemove(revoked, &revokedCount, revoked[i].id);
    for (i = grantedCount - 1; i >= 0; i--)
        if (viewIndex(v, granted[i].id) < 0) entryRemove(granted, &grantedCount, granted[i].id);
    for (i = talkingCount - 1; i >= 0; i--)
        if (talking[i] != v->me && viewIndex(v, talking[i]) < 0) idRemove(talking, &talkingCount, talking[i]);
    if (ignoreUntilSilent && ignoreUntilSilent != v->me && viewIndex(v, ignoreUntilSilent) < 0) ignoreUntilSilent = 0;

    if (speaker && speaker != ignoreUntilSilent && !eligible(v, speaker)) { speaker = 0; releasePending = 0; }
    if (speaker && maxTalkSeconds > 0 && !releasePending && now - speakerSince > (DWORD)maxTalkSeconds * 1000) {
        char buf[160];
        snprintf(buf, sizeof(buf), "max. Sprechzeit (%d s) erreicht - Channel wieder freigegeben.", maxTalkSeconds);
        planMsg(p, buf);
        ignoreUntilSilent = speaker;
        speaker = 0;
    }
    if (releasePending) {
        anyID other = 0;
        for (i = 0; i < talkingCount && !other; i++)
            if (talking[i] != speaker && eligible(v, talking[i])) other = talking[i];
        if (other) { speaker = other; speakerSince = now; releasePending = 0; }
        else if (ticksReached(now, releaseAt)) { speaker = 0; releasePending = 0; }
    }
    if (!speaker)
        for (i = 0; i < talkingCount && !speaker; i++)
            if (eligible(v, talking[i])) { speaker = talking[i]; speakerSince = now; }

    /* Soll-Zustand je Teilnehmer: gesperrt (Sprecher aktiv) oder mit Sprecher-Recht */
    for (i = 0; i < v->count; i++) {
        anyID c = v->ids[i];
        int   isRevoked = entryIndex(revoked, revokedCount, c) >= 0;
        int   known = isRevoked || entryIndex(granted, grantedCount, c) >= 0;
        if (v->immune[i]) continue;
        if (speaker && c != speaker) {
            if (isRevoked) continue;
            if (!known && !v->isTalker[i]) entryAdd(granted, &grantedCount, c, v->uid[i]); /* hatte es vorher nicht */
            else planTalker(p, c, 0);
            entryAdd(revoked, &revokedCount, c, v->uid[i]);
        } else if (isRevoked) {
            planTalker(p, c, 1);
            entryRemove(revoked, &revokedCount, c);
        } else if (!known && !v->isTalker[i]) {
            planTalker(p, c, 1); /* neu im Channel oder beim Start */
            entryAdd(granted, &grantedCount, c, v->uid[i]);
        }
    }
}

/* Lage holen, entscheiden, senden. Nur der Hintergrund-Thread ruft das auf. */
static void refresh(void)
{
    View*  view = (View*)malloc(sizeof(View));
    Plan*  plan = (Plan*)malloc(sizeof(Plan));
    uint64 sch, ch;
    if (!view || !plan) { free(view); free(plan); return; }
    EnterCriticalSection(&lock);
    sch = armed ? armedSch : 0;
    ch = armedChannel;
    dirty = 0; /* was ab jetzt passiert, loest einen weiteren Durchlauf aus */
    LeaveCriticalSection(&lock);
    if (sch) {
        gather(sch, ch, view);
        planInit(plan, sch);
        EnterCriticalSection(&lock);
        if (armed && armedSch == sch) {
            if (disarmReq) {
                disarmReq = 0;
                disarmInto(plan, disarmReason[0] ? disarmReason : NULL);
            } else reconcile(view, plan, GetTickCount());
        }
        LeaveCriticalSection(&lock);
        runPlan(plan);
    }
    free(view);
    free(plan);
}

/* Hintergrund-Thread: der einzige, der Befehle an TS3 schickt */
THREAD_FUNC(watchdog)
{
    (void)arg;
    while (!atomicGet(&stopWorker)) {
        int   due;
        DWORD now;
        Sleep(10);
        now = GetTickCount();
        EnterCriticalSection(&lock);
        due = armed && (dirty || disarmReq || (releasePending && ticksReached(now, releaseAt)) ||
                        (speaker && !releasePending && maxTalkSeconds > 0 && now - speakerSince > (DWORD)maxTalkSeconds * 1000));
        LeaveCriticalSection(&lock);
        if (due) refresh();
    }
    THREAD_RETURN;
}

/* ------------------------------------------------------------------ */
/* Einstellungen und Wiederherstellungsdatei                          */
/* ------------------------------------------------------------------ */

static void configFile(char* out, size_t len, const char* name)
{
    char cfg[MAX_PATH];
    cfg[0] = 0;
    ts3.getConfigPath(cfg, sizeof(cfg));
    snprintf(out, len, "%splugins" PATH_SEP "%s", cfg, name);
}

static void loadSettings(void)
{
    char  path[MAX_PATH + 64], line[128];
    FILE* f;
    configFile(path, sizeof(path), "auto_mute_admin.ini");
    f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "maxtalk=%d", &v) == 1 && v >= 0) maxTalkSeconds = v;
        else if (sscanf(line, "self=%d", &v) == 1) selfLocks = v ? 1 : 0;
        else if (sscanf(line, "hang=%d", &v) == 1 && v >= 0 && v <= MAX_HANG_MS) hangMs = v;
    }
    fclose(f);
}

static void saveSettings(void)
{
    char  path[MAX_PATH + 64];
    FILE* f;
    configFile(path, sizeof(path), "auto_mute_admin.ini");
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "maxtalk=%d\nself=%d\nhang=%d\n", maxTalkSeconds, selfLocks, hangMs);
    fclose(f);
}

/* Restore-Daten, mit Sperre kopiert, ohne Sperre geschrieben */
static struct {
    int    valid;
    char   server[UID_LEN];
    uint64 channel;
    Entry  on[MAX_CLIENTS], off[MAX_CLIENTS];
    int    nOn, nOff;
} pendingSave;

/* Merkt sich (mit Sperre) die Wiederherstellung fuer die Datei */
static void captureRestore(void)
{
    int i;
    pendingSave.valid = armed && armedServerUid[0];
    if (!pendingSave.valid) return;
    strcpy(pendingSave.server, armedServerUid);
    pendingSave.channel = armedChannel;
    pendingSave.nOn = pendingSave.nOff = 0;
    for (i = 0; i < revokedCount; i++)
        if (entryIndex(granted, grantedCount, revoked[i].id) < 0) pendingSave.on[pendingSave.nOn++] = revoked[i];
    for (i = 0; i < grantedCount; i++)
        if (entryIndex(revoked, revokedCount, granted[i].id) < 0) pendingSave.off[pendingSave.nOff++] = granted[i];
}

static void saveRestoreFile(void)
{
    char  path[MAX_PATH + 64];
    FILE* f;
    int   i;
    configFile(path, sizeof(path), "auto_mute_admin_restore.txt");
    if (!pendingSave.valid || pendingSave.nOn + pendingSave.nOff == 0) { remove(path); return; }
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "time=%lld\nserver=%s\nchannel=%llu\n", (long long)time(NULL), pendingSave.server, (unsigned long long)pendingSave.channel);
    for (i = 0; i < pendingSave.nOn; i++) if (pendingSave.on[i].uid[0]) fprintf(f, "1 %s\n", pendingSave.on[i].uid);
    for (i = 0; i < pendingSave.nOff; i++) if (pendingSave.off[i].uid[0]) fprintf(f, "0 %s\n", pendingSave.off[i].uid);
    fclose(f);
}

/* Nach dem Verbinden: offene Wiederherstellung fuer diesen Server nachholen */
static void applyRestoreFile(uint64 sch)
{
    char   path[MAX_PATH + 64], line[160], server[UID_LEN] = "", uid[UID_LEN], *mine = NULL;
    long long when = 0;
    unsigned long long channel = 0;
    int    done = 0, sent = 0;
    FILE*  f;
    configFile(path, sizeof(path), "auto_mute_admin_restore.txt");
    f = fopen(path, "r");
    if (!f) return;
    if (ts3.getServerVariableAsString(sch, VIRTUALSERVER_UNIQUE_IDENTIFIER, &mine) != ERROR_ok || !mine) { fclose(f); return; }
    while (fgets(line, sizeof(line), f)) {
        int on;
        if (sscanf(line, "time=%lld", &when) == 1) continue;
        if (sscanf(line, "server=%63s", server) == 1) {
            if (strcmp(server, mine) != 0) break; /* anderer Server: Datei bleibt fuer spaeter */
            if (time(NULL) - when > RESTORE_MAX_AGE) { done = 1; break; } /* zu alt */
            done = 1;
            continue;
        }
        if (sscanf(line, "channel=%llu", &channel) == 1) continue;
        if (done && channel && sscanf(line, "%d %63s", &on, uid) == 2) {
            anyID* list = NULL;
            int    i;
            if (ts3.getChannelClientList(sch, (uint64)channel, &list) != ERROR_ok || !list) continue;
            for (i = 0; list[i]; i++) {
                char* u = NULL;
                if (ts3.getClientVariableAsString(sch, list[i], CLIENT_UNIQUE_IDENTIFIER, &u) == ERROR_ok && u) {
                    if (strcmp(u, uid) == 0) { setTalker(sch, list[i], on); sent++; }
                    ts3.freeMemory(u);
                }
            }
            ts3.freeMemory(list);
        }
    }
    fclose(f);
    ts3.freeMemory(mine);
    if (done) {
        remove(path);
        if (sent) {
            char buf[160];
            snprintf(buf, sizeof(buf), "Sprecher-Rechte von der letzten Sitzung wiederhergestellt (%d Teilnehmer).", sent);
            say(buf);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Start / Stop / Status                                              */
/* ------------------------------------------------------------------ */

static void printStatus(void)
{
    char buf[320], zeit[32];
    int  a, mt, sl, hm;
    EnterCriticalSection(&lock);
    a = isActive(); mt = maxTalkSeconds; sl = selfLocks; hm = hangMs;
    LeaveCriticalSection(&lock);
    if (mt > 0) snprintf(zeit, sizeof(zeit), "%d s", mt);
    else snprintf(zeit, sizeof(zeit), "unbegrenzt");
    snprintf(buf, sizeof(buf), "ist [b]%s[/b] - max. Sprechzeit: [b]%s[/b] - Nachlaufzeit: [b]%d ms[/b] - eigene Stimme sperrt: [b]%s[/b]",
             a ? "AKTIV" : "AUS", zeit, hm, sl ? "ja" : "nein");
    say(buf);
}

static void arm(uint64 sch)
{
    View* view = (View*)malloc(sizeof(View));
    Plan* plan = (Plan*)malloc(sizeof(Plan));
    char* suid = NULL;
    int   started = 0;
    if (!view || !plan) { free(view); free(plan); return; }
    gather(sch, 0, view);
    planInit(plan, sch);
    if (sch) ts3.getServerVariableAsString(sch, VIRTUALSERVER_UNIQUE_IDENTIFIER, &suid);

    EnterCriticalSection(&lock);
    if (armed && disarmReq) planMsg(plan, "wird gerade gestoppt - bitte gleich noch einmal starten.");
    else if (armed) planMsg(plan, "laeuft bereits. Erst /amadmin stop.");
    else if (!view->myCh) planMsg(plan, "Nicht mit einem Server verbunden.");
    else {
        armed = 1;
        armedSch = sch;
        armedChannel = view->myCh;
        armedServerUid[0] = 0;
        if (suid) { strncpy(armedServerUid, suid, UID_LEN - 1); armedServerUid[UID_LEN - 1] = 0; }
        speaker = 0;
        releasePending = 0;
        ignoreUntilSilent = 0;
        revokedCount = grantedCount = talkingCount = 0;
        permissionWarned = otherErrorWarned = 0;
        disarmReq = 0;
        dirty = 1; /* der Hintergrund-Thread gibt allen ohne Recht das Sprecher-Recht */
        if (view->needed <= 0)
            planMsg(plan, "[color=red]Achtung:[/color] Dieser Channel ist nicht moderiert (Needed Talk Power = 0). "
                          "Ohne Moderation kann jeder sprechen und das Plugin hat keine Wirkung. "
                          "Channel bearbeiten -> Rechte -> 'Needed Talk Power' z. B. auf 50 setzen.");
        planMsg(plan, "gestartet fuer deinen aktuellen Channel.");
        started = 1;
    }
    LeaveCriticalSection(&lock);
    if (suid) ts3.freeMemory(suid);
    runPlan(plan); /* enthaelt hier nur Meldungen */
    if (started) printStatus();
    free(view);
    free(plan);
}

/* Stoppen anfordern; der Hintergrund-Thread stellt den alten Zustand her und meldet reason */
static void disarm(const char* reason, const char* notArmed)
{
    int active;
    EnterCriticalSection(&lock);
    active = isActive();
    if (active) {
        disarmReq = 1;
        strncpy(disarmReason, reason ? reason : "", sizeof(disarmReason) - 1);
        disarmReason[sizeof(disarmReason) - 1] = 0;
    }
    LeaveCriticalSection(&lock);
    if (!active && notArmed) say(notArmed);
}

static void releaseNow(void)
{
    int a;
    EnterCriticalSection(&lock);
    a = isActive();
    if (a) {
        if (speaker) ignoreUntilSilent = speaker;
        speaker = 0;
        releasePending = 0;
        dirty = 1;
    }
    LeaveCriticalSection(&lock);
    if (a) say("Channel manuell freigegeben.");
}

/* ------------------------------------------------------------------ */
/* Pflichtfunktionen                                                  */
/* ------------------------------------------------------------------ */

EXPORT const char* ts3plugin_name(void) { return "Auto-Mute Admin"; }
EXPORT const char* ts3plugin_version(void) { return "1.3"; }
EXPORT int         ts3plugin_apiVersion(void) { return PLUGIN_API_VERSION; }
EXPORT const char* ts3plugin_author(void) { return "13DMIX90 & AI Claude"; }
EXPORT const char* ts3plugin_description(void)
{
    return "Serverweit: Wenn jemand im moderierten Channel spricht, wird allen anderen das Sprecher-Recht entzogen. "
           "Braucht Admin-/Moderatorrechte. Steuerung: Plugins-Menue oder /amadmin start|stop|status|zeit <s>|nachlauf <ms>|selbst.";
}

EXPORT void ts3plugin_setFunctionPointers(const struct TS3Functions funcs) { ts3 = funcs; }

EXPORT int ts3plugin_init(void)
{
    InitializeCriticalSection(&lock);
    memset(rcRing, 0, sizeof(rcRing));
    loadSettings();
    atomicSet(&stopWorker, 0);
    worker = threadStart(watchdog);
    return 0;
}

EXPORT void ts3plugin_shutdown(void)
{
    Plan* plan = (Plan*)malloc(sizeof(Plan));
    atomicSet(&stopWorker, 1);
    threadJoin(worker); /* danach sendet nur noch dieser Thread */
    worker = NULL;
    if (plan) {
        EnterCriticalSection(&lock);
        planInit(plan, armedSch);
        if (armed) {
            captureRestore();         /* falls die Befehle nicht mehr ankommen */
            plan->saveRestore = 1;
            disarmInto(plan, NULL);
        }
        LeaveCriticalSection(&lock);
        runPlan(plan);
        free(plan);
    }
    DeleteCriticalSection(&lock);
    if (pluginID) { free(pluginID); pluginID = NULL; }
}

/* ------------------------------------------------------------------ */
/* Menue, Hotkeys, Chat-Befehl                                        */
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
    return m;
}

EXPORT void ts3plugin_initMenus(struct PluginMenuItem*** menuItems, char** menuIcon)
{
    *menuItems = (struct PluginMenuItem**)malloc(5 * sizeof(struct PluginMenuItem*));
    (*menuItems)[0] = menuItem(MENU_START, "Starten (aktueller Channel)");
    (*menuItems)[1] = menuItem(MENU_STOP, "Stoppen (Zustand wie vor dem Start)");
    (*menuItems)[2] = menuItem(MENU_SELF, "Eigene Stimme sperrt andere an/aus");
    (*menuItems)[3] = menuItem(MENU_STATUS, "Status anzeigen");
    (*menuItems)[4] = NULL;
    *menuIcon = NULL;
}

#define STOPPED "gestoppt - Sprecher-Rechte wie vor dem Start."

static void toggleSelf(void)
{
    EnterCriticalSection(&lock);
    selfLocks = !selfLocks;
    dirty = 1; /* sprechen wir gerade selbst, wird freigegeben */
    LeaveCriticalSection(&lock);
    saveSettings();
    printStatus();
}

EXPORT void ts3plugin_onMenuItemEvent(uint64 sch, enum PluginMenuType type, int menuItemID, uint64 selectedItemID)
{
    (void)type; (void)selectedItemID;
    switch (menuItemID) {
    case MENU_START: arm(sch); break;
    case MENU_STOP: disarm(STOPPED, "ist nicht aktiv."); break;
    case MENU_SELF: toggleSelf(); break;
    case MENU_STATUS: printStatus(); break;
    }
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
    *hotkeys = (struct PluginHotkey**)malloc(3 * sizeof(struct PluginHotkey*));
    (*hotkeys)[0] = hotkey("amadmin_toggle", "Auto-Mute Admin starten/stoppen");
    (*hotkeys)[1] = hotkey("amadmin_release", "Channel sofort freigeben");
    (*hotkeys)[2] = NULL;
}

EXPORT void ts3plugin_onHotkeyEvent(const char* keyword)
{
    if (strcmp(keyword, "amadmin_toggle") == 0) {
        int a;
        EnterCriticalSection(&lock);
        a = isActive();
        LeaveCriticalSection(&lock);
        if (a) disarm(STOPPED, NULL);
        else arm(ts3.getCurrentServerConnectionHandlerID());
    } else if (strcmp(keyword, "amadmin_release") == 0) releaseNow();
}

EXPORT const char* ts3plugin_commandKeyword(void) { return "amadmin"; }

EXPORT int ts3plugin_processCommand(uint64 sch, const char* command)
{
    int v;
    if (strcmp(command, "start") == 0) arm(sch);
    else if (strcmp(command, "stop") == 0) disarm(STOPPED, "ist nicht aktiv.");
    else if (strcmp(command, "status") == 0) printStatus();
    else if (strcmp(command, "frei") == 0) releaseNow();
    else if (strcmp(command, "selbst") == 0 || strcmp(command, "self") == 0) toggleSelf();
    else if (sscanf(command, "zeit %d", &v) == 1 && v >= 0) {
        EnterCriticalSection(&lock);
        maxTalkSeconds = v;
        LeaveCriticalSection(&lock);
        saveSettings();
        printStatus();
    } else if (sscanf(command, "nachlauf %d", &v) == 1 && v >= 0 && v <= MAX_HANG_MS) {
        EnterCriticalSection(&lock);
        hangMs = v;
        LeaveCriticalSection(&lock);
        saveSettings();
        printStatus();
    } else say("Befehle: /amadmin start | stop | frei | status | zeit <Sekunden, 0 = unbegrenzt> | nachlauf <0-3000 ms> | selbst");
    return 0;
}

/* ------------------------------------------------------------------ */
/* TS3-Ereignisse                                                     */
/* ------------------------------------------------------------------ */

EXPORT void ts3plugin_onTalkStatusChangeEvent(uint64 sch, int status, int isReceivedWhisper, anyID clientID)
{
    if (isReceivedWhisper) return;
    EnterCriticalSection(&lock);
    if (armed && sch == armedSch) {
        dirty = 1; /* der Hintergrund-Thread entscheidet und sendet */
        if (status == STATUS_TALKING) {
            idAdd(talking, &talkingCount, clientID);
            if (clientID == speaker) releasePending = 0; /* Aussetzer: spricht weiter */
        } else {
            idRemove(talking, &talkingCount, clientID);
            if (clientID == ignoreUntilSilent) ignoreUntilSilent = 0;
            if (clientID == speaker && !releasePending) {
                if (hangMs > 0) {
                    releasePending = 1;
                    releaseAt = GetTickCount() + (DWORD)hangMs;
                } else speaker = 0;
            }
        }
    }
    LeaveCriticalSection(&lock);
}

static void clientMoved(uint64 sch)
{
    EnterCriticalSection(&lock);
    if (armed && sch == armedSch) dirty = 1; /* reconcile erkennt Neue, Gegangene und den eigenen Channelwechsel */
    LeaveCriticalSection(&lock);
}

EXPORT void ts3plugin_onClientMoveEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, const char* moveMessage)
{
    (void)clientID; (void)oldChannelID; (void)newChannelID; (void)visibility; (void)moveMessage;
    clientMoved(sch);
}

EXPORT void ts3plugin_onClientMoveTimeoutEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, const char* timeoutMessage)
{
    (void)clientID; (void)oldChannelID; (void)newChannelID; (void)visibility; (void)timeoutMessage;
    clientMoved(sch);
}

EXPORT void ts3plugin_onClientMoveMovedEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, anyID moverID, const char* moverName,
                                             const char* moverUniqueIdentifier, const char* moveMessage)
{
    (void)clientID; (void)oldChannelID; (void)newChannelID; (void)visibility; (void)moverID; (void)moverName; (void)moverUniqueIdentifier; (void)moveMessage;
    clientMoved(sch);
}

EXPORT void ts3plugin_onClientKickFromChannelEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, anyID kickerID, const char* kickerName,
                                                   const char* kickerUniqueIdentifier, const char* kickMessage)
{
    (void)clientID; (void)oldChannelID; (void)newChannelID; (void)visibility; (void)kickerID; (void)kickerName; (void)kickerUniqueIdentifier; (void)kickMessage;
    clientMoved(sch);
}

EXPORT void ts3plugin_onClientKickFromServerEvent(uint64 sch, anyID clientID, uint64 oldChannelID, uint64 newChannelID, int visibility, anyID kickerID, const char* kickerName,
                                                  const char* kickerUniqueIdentifier, const char* kickMessage)
{
    (void)clientID; (void)oldChannelID; (void)newChannelID; (void)visibility; (void)kickerID; (void)kickerName; (void)kickerUniqueIdentifier; (void)kickMessage;
    clientMoved(sch);
}

EXPORT void ts3plugin_onConnectStatusChangeEvent(uint64 sch, int newStatus, unsigned int errorNumber)
{
    (void)errorNumber;
    if (newStatus == STATUS_CONNECTION_ESTABLISHED) {
        applyRestoreFile(sch);
        return;
    }
    if (newStatus != STATUS_DISCONNECTED) return;
    EnterCriticalSection(&lock);
    if (armed && sch == armedSch) {
        /* Senden geht nicht mehr: Wiederherstellung fuer das naechste Verbinden merken */
        captureRestore();
        armed = 0; speaker = 0; releasePending = 0; ignoreUntilSilent = 0; disarmReq = 0;
        revokedCount = grantedCount = talkingCount = 0;
        LeaveCriticalSection(&lock);
        saveRestoreFile();
        return;
    }
    LeaveCriticalSection(&lock);
}

/* Antworten des Servers auf unsere Befehle auswerten (v. a. fehlende Rechte) */
EXPORT int ts3plugin_onServerErrorEvent(uint64 sch, const char* errorMessage, unsigned int error, const char* returnCode, const char* extraMessage)
{
    int  ours = isOurReturnCode(returnCode);
    char buf[320];
    (void)sch; (void)extraMessage;
    if (!ours || error == ERROR_ok) return ours;
    if (error == ERROR_client_invalid_id) return 1; /* Teilnehmer gerade gegangen: harmlos */

    buf[0] = 0;
    EnterCriticalSection(&lock);
    if ((error & 0xff00) == 0x0a00) { /* Rechte fehlen */
        if (armed && !permissionWarned) {
            permissionWarned = 1;
            snprintf(buf, sizeof(buf), "[color=red]Fehlende Rechte:[/color] Du darfst anderen kein Sprecher-Recht geben/entziehen (%s). "
                                       "Du brauchst eine Admin-/Moderator-Gruppe mit diesem Recht. Plugin wird gestoppt.", errorMessage ? errorMessage : "?");
            /* ohne Rechte gehen auch Rueckgaben nicht durch: nur Zustand verwerfen */
            armed = 0; speaker = 0; releasePending = 0; ignoreUntilSilent = 0; disarmReq = 0;
            revokedCount = grantedCount = talkingCount = 0;
        }
    } else if (!otherErrorWarned) {
        otherErrorWarned = 1;
        snprintf(buf, sizeof(buf), "[color=red]Serverfehler:[/color] %s (Code %u). Das Plugin laeuft weiter; "
                                   "bei Problemen /amadmin stop.", errorMessage ? errorMessage : "?", error);
    }
    LeaveCriticalSection(&lock);
    if (buf[0]) say(buf);
    return 1; /* Meldung nicht zusaetzlich im Client anzeigen */
}
