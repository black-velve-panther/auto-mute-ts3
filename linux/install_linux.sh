#!/bin/sh
# Installiert die Auto-Mute-Plugins fuer den TeamSpeak-3-Client unter Linux (amd64).
# Als normaler Benutzer ausfuehren (NICHT mit sudo), TeamSpeak 3 vorher beenden.
#
#   sh install_linux.sh          -> nur Auto-Mute (lokal)
#   sh install_linux.sh admin    -> nur Auto-Mute Admin
#   sh install_linux.sh alle     -> beide
set -e

DIR="$(cd "$(dirname "$0")" && pwd)"
DEST="$HOME/.ts3client/plugins"

case "${1:-lokal}" in
    lokal) FILES="auto_mute_linux_amd64.so" ;;
    admin) FILES="auto_mute_admin_linux_amd64.so" ;;
    alle)  FILES="auto_mute_linux_amd64.so auto_mute_admin_linux_amd64.so" ;;
    *) echo "Aufruf: sh install_linux.sh [lokal|admin|alle]"; exit 1 ;;
esac

if [ "$(uname -m)" != "x86_64" ]; then
    echo "Achtung: Dieses System ist $(uname -m). Den TeamSpeak-3-Client gibt es fuer Linux nur als amd64 (x86_64)."
    exit 1
fi

mkdir -p "$DEST"
for f in $FILES; do
    cp "$DIR/$f" "$DEST/$f"
    chmod 755 "$DEST/$f"
    echo "Installiert: $DEST/$f"
done

echo
echo "Fertig. TeamSpeak 3 starten und unter Extras -> Optionen -> Addons pruefen, dass das Plugin aktiviert ist."
