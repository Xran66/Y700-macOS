#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Emergency 1-second AuthorizationDB recovery script for Lenovo Legion Y700 Gen 4 (TB322FC / elden).
#
# Usage:
#   On tablet (as root):
#     sudo bash restore_authdb.sh [--no-restart] [--keep-plugin] [--enable-autologin [user]]
#   From Mac host over SSH:
#     bash tools/EldenUnlock/restore_authdb.sh --remote <user@host> [--no-restart] [--keep-plugin] [--enable-autologin [user]]

set -euo pipefail

BACKUP_DIR="/Library/Application Support/org.elden.EldenUnlock/backup"
PLUGIN_DIR="/Library/Security/SecurityAgentPlugins"

MODE="local"
REMOTE_TARGET=""
NO_RESTART=0
KEEP_PLUGIN=0
ENABLE_AUTOLOGIN=0
AUTOLOGIN_USER="erhai"

while [ $# -gt 0 ]; do
  case "$1" in
    --remote)
      MODE="remote"
      REMOTE_TARGET="${2:-}"
      shift 2
      ;;
    --no-restart) NO_RESTART=1; shift ;;
    --keep-plugin) KEEP_PLUGIN=1; shift ;;
    --enable-autologin)
      ENABLE_AUTOLOGIN=1
      shift
      if [ $# -gt 0 ] && [[ "$1" != --* ]]; then
        AUTOLOGIN_USER="$1"
        shift
      fi
      ;;
    -h|--help)
      sed -n '2,11p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

if [ "$MODE" = "remote" ]; then
  if [ -z "$REMOTE_TARGET" ]; then
    echo "FAIL: --remote requires <user@host>" >&2
    exit 2
  fi
  REMOTE_FLAGS=""
  [ "$NO_RESTART" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --no-restart"
  [ "$KEEP_PLUGIN" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --keep-plugin"
  [ "$ENABLE_AUTOLOGIN" -eq 1 ] && REMOTE_FLAGS="$REMOTE_FLAGS --enable-autologin $AUTOLOGIN_USER"
  ssh "$REMOTE_TARGET" "sudo bash -s -- $REMOTE_FLAGS" < "$0"
  exit $?
fi

if [ "$(id -u)" -ne 0 ]; then
  echo "FAIL: restore_authdb.sh must run as root" >&2
  exit 1
fi

CONSOLE_BAK="$BACKUP_DIR/system.login.console.plist"
SCREENSAVER_BAK="$BACKUP_DIR/system.login.screensaver.plist"

if [ ! -f "$CONSOLE_BAK" ] || [ ! -f "$SCREENSAVER_BAK" ]; then
  echo "FAIL: Missing backup plists in $BACKUP_DIR" >&2
  exit 1
fi

security authorizationdb write system.login.console < "$CONSOLE_BAK"
security authorizationdb write system.login.screensaver < "$SCREENSAVER_BAK"

if [ "$KEEP_PLUGIN" -eq 0 ]; then
  rm -rf "$PLUGIN_DIR/EldenUnlockPlugin.bundle"
fi

if [ "$ENABLE_AUTOLOGIN" -eq 1 ]; then
  defaults write /Library/Preferences/com.apple.loginwindow autoLoginUser -string "$AUTOLOGIN_USER"
  defaults delete /Library/Preferences/com.apple.loginwindow autoLoginUserScreenLocked 2>/dev/null || true
fi

if [ "$NO_RESTART" -eq 0 ]; then
  killall -HUP SecurityAgent 2>/dev/null || true
fi

echo "PASS: Stock AuthorizationDB restored (keep_plugin=$KEEP_PLUGIN enable_autologin=$ENABLE_AUTOLOGIN)"
