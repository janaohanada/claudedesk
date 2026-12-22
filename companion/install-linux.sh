#!/bin/bash
# ClaudeDesk - instalador para Linux
# Uso:  curl -fsSL http://claudedesk.local/install-linux.sh | bash
#
# Descarrega o companion para ~/claudedesk/ e ativa o arranque automatico
# (servico systemd do utilizador, ou ~/.config/autostart se nao houver systemd).
# Desinstalar:
#   systemctl --user disable --now claudedesk.service
#   rm -rf ~/claudedesk ~/.config/systemd/user/claudedesk.service ~/.config/autostart/claudedesk.desktop

set -e

main() {
  TV="__CLAUDEDESK_IP__"
  case "$TV" in __*) TV="claudedesk.local" ;; esac
  DIR="$HOME/claudedesk"
  SCRIPT="$DIR/claudedesk_companion.py"

  echo ""
  echo "  ClaudeDesk - instalar no Linux"
  echo "  ------------------------------"

  # 1. Python 3
  PY="$(command -v python3 || true)"
  if [ -z "$PY" ] || ! "$PY" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1; then
    echo "  [erro] Falta o Python 3.8+. Instala-o (ex: sudo apt install python3) e volta a correr este comando."
    exit 1
  fi
  echo "  [ok] Python: $("$PY" --version 2>&1)"

  # 2. Descarregar o companion
  mkdir -p "$DIR"
  if command -v curl >/dev/null 2>&1; then
    curl -fsSL "http://$TV/companion.py" -o "$SCRIPT.tmp" || { echo "  [erro] Nao consegui falar com o ClaudeDesk em $TV"; exit 1; }
  else
    wget -qO "$SCRIPT.tmp" "http://$TV/companion.py" || { echo "  [erro] Nao consegui falar com o ClaudeDesk em $TV"; exit 1; }
  fi
  mv "$SCRIPT.tmp" "$SCRIPT"
  echo "  [ok] Companion em $SCRIPT"

  # 3. Teste rapido
  if "$PY" "$SCRIPT" --dry-run --once >/dev/null 2>&1; then
    echo "  [ok] Encontrei os dados do Claude Code"
  else
    echo "  [aviso] Ainda nao ha dados do Claude Code neste computador. Assim que o usares, o ClaudeDesk acorda."
  fi

  # 4. Arranque automatico
  if command -v systemctl >/dev/null 2>&1 && systemctl --user show-environment >/dev/null 2>&1; then
    mkdir -p "$HOME/.config/systemd/user"
    cat > "$HOME/.config/systemd/user/claudedesk.service" <<EOF
[Unit]
Description=ClaudeDesk companion (Claude Code -> ClaudeDesk)
After=network-online.target

[Service]
ExecStart=$PY $SCRIPT --log $DIR/companion.log
Restart=on-failure
RestartSec=30

[Install]
WantedBy=default.target
EOF
    systemctl --user daemon-reload
    systemctl --user enable claudedesk.service >/dev/null 2>&1
    systemctl --user restart claudedesk.service
    echo "  [ok] Servico systemd do utilizador ativo (claudedesk.service)"
  else
    mkdir -p "$HOME/.config/autostart"
    cat > "$HOME/.config/autostart/claudedesk.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=ClaudeDesk companion
Exec=$PY $SCRIPT --log $DIR/companion.log
X-GNOME-Autostart-enabled=true
NoDisplay=true
EOF
    pkill -f claudedesk_companion.py >/dev/null 2>&1 || true
    nohup "$PY" "$SCRIPT" --log "$DIR/companion.log" >/dev/null 2>&1 &
    echo "  [ok] Arranque automatico em ~/.config/autostart (e ja esta a correr)"
  fi

  echo ""
  echo "  Pronto! Daqui a uns segundos o ClaudeDesk passa de OFFLINE para LIVE."
  echo "  Registo: $DIR/companion.log"
  echo ""
}

main "$@"
