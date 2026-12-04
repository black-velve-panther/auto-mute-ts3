# Auto-Mute für TeamSpeak 3

*English below.*

Zwei Plugins für TeamSpeak-3-Funk-Gateways, damit im Channel immer nur einer spricht.

| Plugin | Wirkung | Rechte |
|---|---|---|
| **Auto-Mute** (lokal) | Spricht jemand, sind alle anderen **nur für dich** stumm. Optional wird dein Mikrofon gesperrt, solange der Kanal belegt ist. | keine |
| **Auto-Mute Admin** (serverweit) | Spricht jemand, wird allen anderen im Channel das Sprecher-Recht entzogen. Wirkt für **alle**, auch für Handy-Nutzer. | Admin/Moderator |

## Download
**[Neueste Version herunterladen](../../releases/latest)**: unter *Assets* `AutoMute.ts3_plugin` und/oder `AutoMuteAdmin.ts3_plugin` anklicken.

## Voraussetzungen
- TeamSpeak-3-Client mit Plugin-API 26 (gebaut für TS3 3.6.x)
- Windows 64 Bit oder Linux amd64 (Debian, Ubuntu, ...)
- Die Linux-Version ist gebaut, aber noch nicht auf einem echten Linux-PC getestet. Rückmeldungen sind willkommen.
- Android/iOS: nicht möglich, die TeamSpeak-Apps laden keine Plugins.

## Installation
**Windows:** TeamSpeak 3 ganz schließen, Doppelklick auf die `.ts3_plugin`-Datei, TeamSpeak 3 starten. Unter *Extras → Optionen → Addons* prüfen, dass das Plugin aktiv ist.

**Linux:** TeamSpeak 3 beenden, dann als normaler Benutzer (nicht mit sudo):
```sh
sh install_linux.sh          # nur Auto-Mute (lokal)
sh install_linux.sh admin    # nur Auto-Mute Admin
sh install_linux.sh alle     # beide
```
Oder die `.so`-Datei von Hand nach `~/.ts3client/plugins/` kopieren.

## Auto-Mute (lokal)
- Spricht jemand im Channel, werden alle anderen für dich lokal stummgeschaltet. Am Server ändert sich nichts, die anderen merken nichts.
- **Sendesperre** (Standard an): Solange ein anderer sendet, ist dein Mikrofon aus. Sprichst du schon, wirst du nicht abgeschnitten.
- **Nachlaufzeit** (Standard 500 ms): Kurze Pausen geben den Kanal noch nicht frei. Fängt in dieser Zeit ein anderer an, wird direkt auf ihn umgeschaltet.
- Wen du selbst stummgeschaltet hattest, bleibt stumm.
- Bedienung: Menü *Plugins → Auto-Mute*, Hotkeys, Chat: `/automute an | aus | selbst | sperre | nachlauf <ms> | status`

## Auto-Mute Admin (serverweit)
- Voraussetzung: moderierter Channel (z. B. *Needed Talk Power* 50) und Rechte, das Sprecher-Recht zu vergeben.
- Läuft nur auf dem Admin-PC; die Teilnehmer brauchen nichts.
- **Stop stellt den Zustand von vor dem Start wieder her**: Wer vorher Sprecher-Recht hatte, hat es wieder, wer keins hatte, bekommt keins.
- Bricht die Verbindung ab oder wird TS3 beendet, wird der alte Zustand beim nächsten Verbinden mit demselben Server (innerhalb von 12 Stunden) automatisch wiederhergestellt.
- Maximale Sprechzeit (Standard 30 s, `zeit 0` = unbegrenzt, z. B. für SSTV).
- Bedienung: Menü *Plugins → Auto-Mute Admin*, Hotkeys, Chat: `/amadmin start | stop | frei | status | zeit <s> | nachlauf <ms> | selbst`

## Gut zu wissen
- Beide Plugins dürfen gleichzeitig installiert sein. Läuft das Admin-Plugin, das lokale mit `/automute aus` abschalten.
- Es werden nur Änderungen an den Server geschickt. Bei sehr großen Channels kann der Server das Admin-Plugin trotzdem bremsen (Anti-Flood). Abhilfe: der Admin-Gruppe `b_client_ignore_antiflood` geben.
- Die Plugins bauen keine eigenen Netzwerkverbindungen auf. Einstellungen stehen in `auto_mute.ini` bzw. `auto_mute_admin.ini` im Plugin-Ordner von TS3.
- Die Oberfläche ist deutsch.

## Selbst bauen
1. [TeamSpeak 3 Client Plugin SDK](https://github.com/TeamSpeak-Systems/ts3client-pluginsdk) herunterladen (nicht enthalten).
2. [Zig](https://ziglang.org) installieren (getestet mit 0.17.1).
3. `.\build.ps1 -Sdk <Pfad zum SDK-Ordner>`  
   Ergebnis: `AutoMute.ts3_plugin` und `AutoMuteAdmin.ts3_plugin`. Die Linux-Dateien entstehen Byte für Byte gleich wie im Release; die Windows-DLLs und die ZIP-Dateien können sich wegen Zeitstempeln unterscheiden.

## Testen
Der Test lädt die echte DLL mit einem nachgebildeten TeamSpeak, spielt Sprech-, Wechsel- und Fehlerereignisse ab und prüft, welche Befehle gesendet werden. Ein Belastungstest prüft, dass sich Plugin und TS3 nicht gegenseitig blockieren.

```powershell
zig cc -target x86_64-windows-gnu -I <SDK>\include -o test_automute.exe test\test_automute.c
.\test_automute.exe build\auto_mute\plugins\auto_mute_win64.dll lokal
.\test_automute.exe build\auto_mute_admin\plugins\auto_mute_admin_win64.dll admin
```

## Sicherheit
- Prüfsummen (SHA-256) stehen in `SHA256SUMS.txt` beim Release.

## Versionen
Siehe [CHANGELOG.md](CHANGELOG.md).

## English
Two TeamSpeak 3 plugins for radio gateways, so only one person talks at a time.

- **Auto-Mute** (local, no permissions needed): while someone talks in your channel, everyone else is muted for you only. Optional mic lock while the channel is busy. Hang time (500 ms) bridges short gaps.
- **Auto-Mute Admin** (server-wide, needs admin/moderator rights in a moderated channel): while someone talks, all others lose talk power. Works for everyone, including mobile users. Stopping restores the state from before the start, also after a disconnect (same server, within 12 hours).

Windows 64-bit and Linux amd64 (Linux build not yet tested on real hardware), TS3 client with plugin API 26 (3.6.x). Download: see [Releases](../../releases/latest). Close TS3, double-click the `.ts3_plugin` file, start TS3. Linux: `sh install_linux.sh [lokal|admin|alle]`. The user interface is in German. Build: `.\build.ps1 -Sdk <path to the TS3 plugin SDK>` (SDK not included). Problems or ideas: please open an [issue](../../issues).

## Autor / Author
13DMIX90 & AI Claude. Idee: 13DMIX90, Umsetzung mit KI (Claude). Idea by 13DMIX90, implemented with AI (Claude).

Unabhängiges Projekt, nicht mit TeamSpeak verbunden. Independent project, not affiliated with TeamSpeak.
