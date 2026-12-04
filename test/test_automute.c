/* Laedt das echte Auto-Mute- bzw. Auto-Mute-Admin-Plugin mit einem nachgebildeten
 * TS3 und prueft, welche Befehle es an den Server schickt.
 *   test_automute.exe <dll> lokal
 *   test_automute.exe <dll> admin
 * Der nachgebildete TS3 haelt bei jedem Aufruf eine eigene "interne Sperre",
 * wie der echte Client. Ein Plugin, das TS3 aufruft, waehrend es seine eigene
 * Sperre haelt, bleibt im Haenger-Test stecken. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "teamspeak/public_definitions.h"
#include "teamspeak/public_rare_definitions.h"
#include "teamspeak/public_errors.h"
#include "plugin_definitions.h"
#include "ts3_functions.h"

#define N 12
static CRITICAL_SECTION ts3mx; /* "interne Sperre" von TS3 */
static uint64 chan[N];
static int    localMuted[N], manualMuted[N], talker[N], tp[N];
static int    inputMuted = 0, pendingInput = -1, connected = 1;
static int    muteCmds, unmuteCmds, micCmds, talkerCmds, fails;
static char   lastMute[200], lastUnmute[200], lastMsg[600], lastRc[64], cfgDir[MAX_PATH];
static int    rcCounter;

#undef IN
#undef OUT
#define IN  EnterCriticalSection(&ts3mx)
#define OUT LeaveCriticalSection(&ts3mx)

static void listStr(char* out, const anyID* ids) { int i; out[0] = 0; for (i = 0; ids[i]; i++) sprintf(out + strlen(out), "%s%d", i ? "," : "", ids[i]); }

static unsigned int fClientID(uint64 s, anyID* r) { IN; *r = connected ? 1 : 0; OUT; return connected ? ERROR_ok : 1; }
static unsigned int fChan(uint64 s, anyID c, uint64* r) { unsigned e; IN; *r = c < N ? chan[c] : 0; e = *r ? ERROR_ok : ERROR_client_invalid_id; OUT; return e; }
static unsigned int fChanList(uint64 s, uint64 ch, anyID** r)
{
    int i, n = 0; IN; *r = calloc(N + 1, sizeof(anyID));
    for (i = 1; i < N; i++) if (chan[i] == ch) (*r)[n++] = (anyID)i;
    OUT; return ERROR_ok;
}
static unsigned int fClientList(uint64 s, anyID** r)
{
    int i, n = 0; IN; *r = calloc(N + 1, sizeof(anyID));
    for (i = 1; i < N; i++) if (chan[i]) (*r)[n++] = (anyID)i;
    OUT; return ERROR_ok;
}
static unsigned int fFree(void* p) { free(p); return ERROR_ok; }
static unsigned int fVarInt(uint64 s, anyID c, size_t flag, int* r)
{
    IN;
    if (flag == CLIENT_IS_MUTED) *r = localMuted[c] || manualMuted[c];
    else if (flag == CLIENT_IS_TALKER) *r = talker[c];
    else if (flag == CLIENT_TALK_POWER) *r = tp[c];
    else *r = 0;
    OUT; return ERROR_ok;
}
static unsigned int fVarStr(uint64 s, anyID c, size_t flag, char** r)
{
    if (c >= N || !chan[c] || flag != CLIENT_UNIQUE_IDENTIFIER) return 1;
    *r = malloc(16); sprintf(*r, "UID-%d", c); return ERROR_ok;
}
static unsigned int fSrvStr(uint64 s, size_t flag, char** r) { *r = _strdup("SRV-1"); return ERROR_ok; }
static unsigned int fChanInt(uint64 s, uint64 ch, size_t flag, int* r) { *r = flag == CHANNEL_NEEDED_TALK_POWER ? 50 : 0; return ERROR_ok; }
static unsigned int fSelfGet(uint64 s, size_t flag, int* r) { IN; *r = flag == CLIENT_INPUT_MUTED ? inputMuted : 0; OUT; return ERROR_ok; }
static unsigned int fSelfSet(uint64 s, size_t flag, int v) { IN; if (flag == CLIENT_INPUT_MUTED) pendingInput = v; OUT; return ERROR_ok; }
static unsigned int fFlush(uint64 s, const char* rc) { IN; if (pendingInput >= 0) { inputMuted = pendingInput; pendingInput = -1; micCmds++; } OUT; return ERROR_ok; }
static unsigned int fMute(uint64 s, const anyID* ids, const char* rc) { int i; IN; for (i = 0; ids[i]; i++) localMuted[ids[i]] = 1; muteCmds++; listStr(lastMute, ids); OUT; return ERROR_ok; }
static unsigned int fUnmute(uint64 s, const anyID* ids, const char* rc) { int i; IN; for (i = 0; ids[i]; i++) localMuted[ids[i]] = 0; unmuteCmds++; listStr(lastUnmute, ids); OUT; return ERROR_ok; }
static unsigned int fTalker(uint64 s, anyID c, int on, const char* rc) { IN; talker[c] = on; talkerCmds++; if (rc) strcpy(lastRc, rc); OUT; return ERROR_ok; }
static void         fRc(const char* id, char* out, size_t n) { snprintf(out, n, "PI_%s_%d", id, ++rcCounter); }
static void         fPrint(const char* m) { strncpy(lastMsg, m, sizeof(lastMsg) - 1); printf("   [chat] %s\n", m); }
static void         fCfg(char* p, size_t n) { strncpy(p, cfgDir, n); }
static uint64       fCur(void) { return 1; }

/* Plugin-Funktionen */
static void (*onTalk)(uint64, int, int, anyID);
static void (*onMove)(uint64, anyID, uint64, uint64, int, const char*);
static void (*onConnect)(uint64, int, unsigned int);
static int (*onError)(uint64, const char*, unsigned int, const char*, const char*);
static int (*command)(uint64, const char*);
static void (*pluginShutdown)(void);

static void check(const char* what, int ok) { printf("%s  %s\n", ok ? "OK  " : "FAIL", what); fails += !ok; fflush(stdout); }
static void talk(anyID c, int on) { IN; onTalk(1, on ? STATUS_TALKING : STATUS_NOT_TALKING, 0, c); OUT; Sleep(30); } /* Plugin sendet im Hintergrund */
static void move(anyID c, uint64 to) { uint64 from; IN; from = chan[c]; chan[c] = to; onMove(1, c, from, to, 0, ""); OUT; Sleep(30); }
static void cmd(const char* c) { IN; command(1, c); OUT; Sleep(30); }

/* Simuliert TS3, das Ereignisse liefert, waehrend der Hintergrund-Thread des Plugins arbeitet */
static volatile LONG stressDone;
static int stressAdmin;
static DWORD WINAPI stress(LPVOID a)
{
    int i;
    for (i = 0; i < 60; i++) {
        IN; onTalk(1, STATUS_TALKING, 0, 2); Sleep(2); OUT;
        Sleep(20);
        IN; onTalk(1, STATUS_NOT_TALKING, 0, 2); Sleep(2); OUT;
        Sleep(i % 3 == 0 ? 80 : 30); /* mal laeuft die Nachlaufzeit ab, mal nicht */
        IN; Sleep(30); OUT;          /* TS3 "beschaeftigt", waehrend der Plugin-Thread zuschlaegt */
    }
    InterlockedExchange(&stressDone, 1);
    return 0;
}
static void stressTest(void)
{
    HANDLE t = CreateThread(NULL, 0, stress, NULL, 0, NULL);
    DWORD  r = WaitForSingleObject(t, 20000);
    check("kein Haenger, wenn TS3 und Plugin-Thread gleichzeitig arbeiten", r == WAIT_OBJECT_0);
    if (r != WAIT_OBJECT_0) { printf("\n%d Fehler (Haenger - Test abgebrochen)\n", fails); fflush(stdout); ExitProcess(99); }
    CloseHandle(t);
}

static void local(void)
{
    int m, u, k;
    chan[1] = chan[2] = chan[3] = chan[4] = chan[5] = 5; chan[6] = 7; manualMuted[5] = 1;

    talk(2, 1);
    check("2 spricht: 3 und 4 stumm, ein Befehl", localMuted[3] && localMuted[4] && muteCmds == 1);
    check("von Hand stummgeschalteter 5 nicht angefasst", strchr(lastMute, '5') == NULL);
    check("Sendesperre: eigenes Mikro aus", inputMuted == 1);
    talk(2, 0);
    check("2 hoert auf: waehrend Nachlaufzeit noch stumm", localMuted[3] && unmuteCmds == 0 && inputMuted == 1);
    Sleep(700);
    check("nach Nachlaufzeit alle frei (ein Befehl), Mikro frei", !localMuted[3] && !localMuted[4] && unmuteCmds == 1 && inputMuted == 0);
    check("5 bleibt von Hand stumm", manualMuted[5] && strchr(lastUnmute, '5') == NULL);

    m = muteCmds; u = unmuteCmds; k = micCmds;
    talk(2, 1); Sleep(100); talk(2, 0); Sleep(200); talk(2, 1); Sleep(100); talk(2, 0); Sleep(150); talk(2, 1); Sleep(100); talk(2, 0); Sleep(700);
    check("3 Aussetzer: nur ein Stumm-/Frei-Zyklus", muteCmds == m + 1 && unmuteCmds == u + 1 && micCmds == k + 2);

    talk(2, 1);
    move(6, 5);
    check("Neuer kommt in den Channel, waehrend 2 spricht: stumm", localMuted[6] == 1);
    move(3, 7);
    check("Stummer 3 geht in anderen Channel: freigegeben", localMuted[3] == 0);
    u = unmuteCmds;
    move(4, 0);
    check("Stummer 4 verlaesst den Server: kein Befehl fuer ihn", unmuteCmds == u);
    move(2, 7); Sleep(50);
    check("Sprecher geht: sofort frei, ohne Nachlaufzeit", !localMuted[6] && inputMuted == 0);
    move(2, 5); move(3, 5);

    talk(1, 1);
    check("ich spreche: andere stumm, mein Mikro bleibt an", localMuted[2] && localMuted[3] && localMuted[6] && inputMuted == 0);
    talk(1, 0); Sleep(700);
    check("ich hoere auf: alle frei", !localMuted[2] && !localMuted[3] && !localMuted[6]);

    cmd("sperre"); /* Sendesperre aus */
    talk(2, 1); talk(2, 0); m = muteCmds; u = unmuteCmds;
    talk(1, 1);
    check("Wechsel in der Nachlaufzeit: nur 2 neu stumm, sonst nichts", muteCmds == m + 1 && strcmp(lastMute, "2") == 0 && unmuteCmds == u);
    talk(1, 0); Sleep(700);
    check("danach alle frei", !localMuted[2] && !localMuted[3] && !localMuted[6]);
    cmd("sperre"); /* wieder an */

    talk(2, 1);
    cmd("aus");
    check("/automute aus: alle frei, Mikro frei", !localMuted[3] && !localMuted[6] && inputMuted == 0);
    talk(2, 0); cmd("an"); Sleep(700);

    cmd("nachlauf 0");
    talk(2, 1); talk(2, 0);
    check("Nachlaufzeit 0: sofort frei", !localMuted[3] && inputMuted == 0);
    cmd("nachlauf 40");
    stressTest();
    Sleep(300);
    check("nach Stresstest alle frei", !localMuted[3] && !localMuted[6] && inputMuted == 0);
    cmd("nachlauf 500");

    talk(2, 1);
    IN; connected = 0; memset(localMuted, 0, sizeof(localMuted)); onConnect(1, STATUS_DISCONNECTED, 0); OUT; Sleep(30); /* TS3 vergisst Stummschaltungen */
    check("Verbindung weg: Mikro wieder frei", inputMuted == 0);
    connected = 1; talk(2, 0); Sleep(100);
    talk(2, 1);
    check("nach neuem Verbinden: 2 spricht, 3 und 6 stumm", localMuted[3] && localMuted[6] && inputMuted == 1);
    pluginShutdown();
    check("TS3 beenden waehrend 2 spricht: alle frei, Mikro frei", !localMuted[3] && !localMuted[6] && inputMuted == 0);
}

static void admin(void)
{
    char path[MAX_PATH + 64]; FILE* f; int c;
    chan[1] = chan[2] = chan[3] = chan[4] = chan[5] = 5; chan[6] = 7;
    tp[1] = 75; tp[5] = 60; talker[4] = 1;

    cmd("start");
    check("Start: 2 und 3 bekommen Recht, 4 hatte es schon, 5 braucht keins", talker[2] && talker[3] && talker[4] && !talker[5] && talkerCmds == 2);
    talk(2, 1);
    check("2 spricht: 3 und 4 gesperrt", talker[2] && !talker[3] && !talker[4] && talkerCmds == 4);
    talk(2, 0);
    check("Nachlaufzeit: noch gesperrt", !talker[3]);
    Sleep(700);
    check("danach alle frei", talker[3] && talker[4] && talkerCmds == 6);

    c = talkerCmds;
    talk(2, 1); Sleep(100); talk(2, 0); Sleep(200); talk(2, 1); Sleep(100); talk(2, 0); Sleep(700);
    check("Aussetzer: nur ein Sperr-/Frei-Zyklus (4 Befehle)", talkerCmds == c + 4);

    talk(2, 1);
    c = talkerCmds;
    move(6, 5); /* betritt moderierten Channel ohne Recht */
    check("Neuer waehrend 2 spricht: bleibt ohne Recht, kein Befehl", !talker[6] && talkerCmds == c);
    talk(2, 0); Sleep(700);
    check("danach bekommt auch der Neue das Recht", talker[6]);

    cmd("zeit 1");
    talk(2, 1); Sleep(1400);
    check("max. Sprechzeit: Channel frei", talker[3] && talker[4] && talker[6] && strstr(lastMsg, "max. Sprechzeit"));
    talk(2, 0); Sleep(100);
    cmd("zeit 0");

    talk(2, 1);
    IN; onError(1, "invalid clientID", ERROR_client_invalid_id, lastRc, ""); OUT; Sleep(30);
    talk(2, 0); Sleep(700); talk(3, 1);
    check("Fehler 'Client weg' stoppt das Plugin nicht", !talker[2] && !talker[4]);
    cmd("stop");
    check("Stop: Zustand wie vorher (2,3,6 ohne Recht, 4 mit)", !talker[2] && !talker[3] && talker[4] && !talker[6] && !talker[5]);
    talk(3, 0);

    cmd("start"); talk(2, 1);
    check("Neustart, 2 spricht", talker[2] && !talker[3] && !talker[4]);
    IN; connected = 0; onConnect(1, STATUS_DISCONNECTED, 0); OUT; Sleep(30);
    sprintf(path, "%splugins\\auto_mute_admin_restore.txt", cfgDir);
    f = fopen(path, "r");
    check("Verbindung weg: Wiederherstellung in Datei gemerkt", f != NULL);
    if (f) fclose(f);
    connected = 1;
    IN; onConnect(1, STATUS_CONNECTION_ESTABLISHED, 0); OUT; Sleep(30);
    check("neu verbunden: 4 hat Recht zurueck, 2,3,6 wieder ohne", talker[4] && !talker[2] && !talker[3] && !talker[6]);
    f = fopen(path, "r");
    check("Datei danach geloescht", f == NULL);
    if (f) fclose(f);

    cmd("start"); talk(2, 1);
    IN; onError(1, "insufficient client permissions", ERROR_permissions_client_insufficient, lastRc, ""); OUT; Sleep(30);
    check("fehlende Rechte: Meldung und gestoppt", strstr(lastMsg, "Fehlende Rechte") != NULL);
    talk(2, 0);
    talker[2] = talker[3] = talker[6] = 0; talker[4] = 1;

    cmd("start"); talk(2, 1);
    move(1, 7);
    check("ich verlasse den Channel: gestoppt, Zustand wie vorher", !talker[2] && !talker[3] && talker[4] && !talker[6]);
    move(1, 5); talk(2, 0);

    cmd("start"); cmd("nachlauf 40"); cmd("zeit 1");
    stressTest();
    Sleep(300);
    cmd("zeit 30"); cmd("nachlauf 500");
    talk(2, 1);
    pluginShutdown();
    check("TS3 beenden: Zustand wie vorher gesendet", !talker[2] && !talker[3] && talker[4] && !talker[6]);
    f = fopen(path, "r");
    check("und fuer den naechsten Start gemerkt", f != NULL);
    if (f) { fclose(f); remove(path); }
}

int main(int argc, char** argv)
{
    struct TS3Functions t;
    HMODULE m;
    char    d[MAX_PATH];
    if (argc < 3) return 2;
    InitializeCriticalSection(&ts3mx);
    m = LoadLibraryA(argv[1]);
    if (!m) { printf("DLL laedt nicht\n"); return 1; }
#define P(type, name) __typeof__(type) name = (__typeof__(type))(void*)GetProcAddress(m, "ts3plugin_" #name)
    P(void (*)(const struct TS3Functions), setFunctionPointers);
    P(int (*)(void), init);
    P(void (*)(const char*), registerPluginID);
    onTalk = (void*)GetProcAddress(m, "ts3plugin_onTalkStatusChangeEvent");
    onMove = (void*)GetProcAddress(m, "ts3plugin_onClientMoveEvent");
    onConnect = (void*)GetProcAddress(m, "ts3plugin_onConnectStatusChangeEvent");
    onError = (void*)GetProcAddress(m, "ts3plugin_onServerErrorEvent");
    command = (void*)GetProcAddress(m, "ts3plugin_processCommand");
    pluginShutdown = (void*)GetProcAddress(m, "ts3plugin_shutdown");

    memset(&t, 0, sizeof(t));
    t.getClientID = fClientID; t.getChannelOfClient = fChan; t.getChannelClientList = fChanList; t.getClientList = fClientList;
    t.freeMemory = fFree; t.getClientVariableAsInt = fVarInt; t.getClientVariableAsString = fVarStr;
    t.getServerVariableAsString = (void*)fSrvStr; t.getChannelVariableAsInt = (void*)fChanInt;
    t.getClientSelfVariableAsInt = (void*)fSelfGet; t.setClientSelfVariableAsInt = (void*)fSelfSet; t.flushClientSelfUpdates = fFlush;
    t.requestMuteClientsTemporary = fMute; t.requestUnmuteClientsTemporary = fUnmute; t.requestClientSetIsTalker = fTalker;
    t.createReturnCode = fRc; t.printMessageToCurrentTab = fPrint; t.getConfigPath = fCfg; t.getCurrentServerConnectionHandlerID = fCur;

    GetTempPathA(sizeof(d), d); strcat(d, "automutetest\\"); strcpy(cfgDir, d);
    CreateDirectoryA(d, NULL); strcat(d, "plugins"); CreateDirectoryA(d, NULL);
    { char x[MAX_PATH + 40]; sprintf(x, "%s\\auto_mute.ini", d); remove(x); sprintf(x, "%s\\auto_mute_admin.ini", d); remove(x);
      sprintf(x, "%s\\auto_mute_admin_restore.txt", d); remove(x); }

    setFunctionPointers(t);
    if (registerPluginID) registerPluginID("test");
    if (init()) return 1;
    stressAdmin = strcmp(argv[2], "admin") == 0;
    if (stressAdmin) admin(); else local();
    printf("\n%d Fehler\n", fails);
    return fails;
}
