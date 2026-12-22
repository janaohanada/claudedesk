#!/bin/bash
# ClaudeDesk - instalador para macOS
# Uso (no Terminal):  curl -fsSL http://claudedesk.local/install-mac.sh | bash
#
# Descarrega o companion para ~/claudedesk/ e cria um LaunchAgent para que
# arranque sozinho sempre que o Mac liga. Desinstalar:
#   launchctl unload ~/Library/LaunchAgents/local.claudedesk.companion.plist
#   rm -rf ~/claudedesk ~/Library/LaunchAgents/local.claudedesk.companion.plist

set -e

main() {
  TV="__CLAUDEDESK_IP__"
  case "$TV" in __*) TV="claudedesk.local" ;; esac
  DIR="$HOME/claudedesk"
  SCRIPT="$DIR/claudedesk_companion.py"
  LABEL="local.claudedesk.companion"
  PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"

  echo ""
  echo "  ClaudeDesk - instalar no Mac"
  echo "  ----------------------------"

  # 1. Python 3
  PY="$(command -v python3 || true)"
  if [ -z "$PY" ] || ! "$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1; then
    echo ""
    echo "  Falta o Python 3. Vou abrir o instalador das 'Ferramentas de linha de comando' da Apple."
    echo "  Quando terminar, volta a colar o mesmo comando no Terminal."
    xcode-select --install >/dev/null 2>&1 || true
    exit 1
  fi
  echo "  [ok] Python: $("$PY" --version 2>&1)"

  # 2. Descarregar o companion
  mkdir -p "$DIR"
  if ! curl -fsSL "http://$TV/companion.py" -o "$SCRIPT.tmp"; then
    echo "  [erro] Nao consegui falar com o ClaudeDesk em $TV. Esta ligado e no mesmo Wi-Fi?"
    exit 1
  fi
  mv "$SCRIPT.tmp" "$SCRIPT"
  echo "  [ok] Companion em $SCRIPT"

  # 3. Teste rapido (le os dados do Claude Code sem enviar)
  if "$PY" "$SCRIPT" --dry-run --once >/dev/null 2>&1; then
    echo "  [ok] Encontrei os dados do Claude Code"
  else
    echo "  [aviso] Ainda nao ha dados do Claude Code neste Mac. Assim que o usares, o ClaudeDesk acorda."
  fi

  # 4. LaunchAgent (arranca com o Mac e reinicia se falhar)
  mkdir -p "$HOME/Library/LaunchAgents"
  cat > "$PLIST" <<PLISTEOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>$LABEL</string>
  <key>ProgramArguments</key>
  <array>
    <string>$PY</string>
    <string>$SCRIPT</string>
    <string>--log</string>
    <string>$DIR/companion.log</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key>
  <dict><key>SuccessfulExit</key><false/></dict>
  <key>ThrottleInterval</key><integer>30</integer>
  <key>ProcessType</key><string>Background</string>
</dict>
</plist>
PLISTEOF
  launchctl unload "$PLIST" >/dev/null 2>&1 || true
  launchctl load -w "$PLIST"
  echo "  [ok] Arranque automatico ativo ($PLIST)"

  echo ""
  echo "  Pronto! Daqui a uns segundos o ClaudeDesk passa de OFFLINE para LIVE."
  echo "  Se o macOS perguntar se o python3 pode encontrar dispositivos na rede local, carrega em Permitir."
  echo "  Registo: $DIR/companion.log"
  echo ""
}

main "$@"
