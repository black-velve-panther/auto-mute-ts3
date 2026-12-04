# Versionen / Changelog

## 1.3 (2026-12-03)
Beide Plugins:
- Neu: Nachlaufzeit (Standard 500 ms, einstellbar 0–3000 ms). Kurze Pausen geben den Kanal nicht frei; spricht in dieser Zeit ein anderer, wird direkt auf ihn umgeschaltet.
- Weniger Befehle an den Server: Es wird nur noch gesendet, was sich ändert (hilft gegen Anti-Flood).
- Stabiler: Das Plugin ruft TeamSpeak nie auf, während es intern gesperrt ist, und alle Befehle gehen in fester Reihenfolge über einen einzigen Hintergrund-Thread. Behebt seltene Hänger und vertauschte Befehle.

Auto-Mute (lokal):
- `/automute aus` schaltet auch die Sendesperre ab.
- Neu: `/automute nachlauf <ms>`.

Auto-Mute Admin:
- Stop stellt den Zustand von vor dem Start wieder her (wer vorher kein Sprecher-Recht hatte, bekommt keins).
- Nach Verbindungsabbruch oder Beenden von TS3 wird der alte Zustand beim nächsten Verbinden mit demselben Server (innerhalb von 12 Stunden) wiederhergestellt.
- Neu: `/amadmin frei` und Hotkey „Channel sofort freigeben“, `/amadmin nachlauf <ms>`.
- Fehlende Rechte: Das Plugin stoppt mit einer Meldung, statt weiterzumachen.

English: hang time, fewer server commands, more robust threading; admin plugin restores the original talk power on stop and after a disconnect.

## 1.2 und früher
- Lokales Auto-Mute mit Sendesperre, serverweites Admin-Plugin, Linux-Build.
- Local auto-mute with mic lock, server-wide admin plugin, Linux build.
