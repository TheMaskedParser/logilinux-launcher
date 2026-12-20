#!/usr/bin/env bash
# Install keypad-launcher as a systemd user service.
#
# Installs the binary, udev rule and systemd unit. Never touches an existing
# config, and ships no icons: buttons and icons are entirely user-provided.
set -euo pipefail

if [[ $EUID -eq 0 ]]; then
  echo "Error: run this as your normal user, not with sudo." >&2
  echo "It installs into your home directory and user session, and will" >&2
  echo "prompt for sudo itself for the one step that needs it (udev rule)." >&2
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
BIN_DIR="$HOME/.local/bin"
CONF_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/logilinux"
CONF_FILE="$CONF_DIR/keypad-launcher.conf"
UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"

echo "==> Building"
cmake -S "$REPO_DIR" -B "$REPO_DIR/build" >/dev/null
cmake --build "$REPO_DIR/build" --target keypad-launcher -j"$(nproc)"

echo "==> Installing binary to $BIN_DIR"
install -Dm755 "$REPO_DIR/build/tools/keypad-launcher" "$BIN_DIR/keypad-launcher"

if [[ -f "$CONF_FILE" ]]; then
  echo "==> Keeping existing config $CONF_FILE"
else
  echo "==> Writing example config $CONF_FILE"
  install -Dm644 "$SCRIPT_DIR/keypad-launcher.conf.example" "$CONF_FILE"
fi
mkdir -p "$CONF_DIR/icons"

UDEV_RULE=/etc/udev/rules.d/70-logitech-mx-keypad.rules
if cmp -s "$SCRIPT_DIR/70-logitech-mx-keypad.rules" "$UDEV_RULE"; then
  echo "==> udev rule already installed"
else
  echo "==> Installing udev rule (requires sudo)"
  sudo install -Dm644 "$SCRIPT_DIR/70-logitech-mx-keypad.rules" "$UDEV_RULE"
  sudo udevadm control --reload-rules
  sudo udevadm trigger --subsystem-match=hidraw --subsystem-match=input
fi

echo "==> Installing systemd user service"
install -Dm644 "$SCRIPT_DIR/keypad-launcher.service" "$UNIT_DIR/keypad-launcher.service"
systemctl --user daemon-reload

# A config with no button lines would make the daemon exit and systemd restart
# it in a loop, so only enable the service once something is configured.
if grep -qE '^[[:space:]]*[0-8][[:space:]]' "$CONF_FILE"; then
  systemctl --user enable keypad-launcher.service
  systemctl --user restart keypad-launcher.service
  echo
  echo "Done. Check status with:"
  echo "  systemctl --user status keypad-launcher"
  echo "  journalctl --user -u keypad-launcher -f"
else
  echo
  echo "Installed, but no buttons are configured yet. Next steps:"
  echo "  1. Put 118x118 JPEG icons in $CONF_DIR/icons/"
  echo "  2. Add button lines to $CONF_FILE (see the examples inside)"
  echo "  3. systemctl --user enable --now keypad-launcher"
fi
