#!/usr/bin/env bash
# Install QAConanChat into a Conan server's Conan-Api plugin directory.
# Copies the DLL + PluginInfo.json always; seeds config.json ONLY if absent
# (preserves operator edits). Never starts/stops the server.
#
# Usage: install.sh <path-to-Win64>   (the dir containing ConanSandboxServer + Conan-Api/)
set -euo pipefail
WIN64="${1:?usage: install.sh <path-to-Win64>}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
DEST="$WIN64/Conan-Api/Plugins/QAConanChat"

mkdir -p "$DEST"
cp -f "$HERE/QAConanChat.dll"          "$DEST/QAConanChat.dll"
cp -f "$HERE/configs/PluginInfo.json"  "$DEST/PluginInfo.json"
if [ ! -f "$DEST/config.json" ]; then
  cp -f "$HERE/configs/config.json" "$DEST/config.json"
  echo "seeded config.json (edit base_url/bearer/server_id for this server)"
else
  echo "kept existing config.json"
fi
echo "installed QAConanChat -> $DEST"
echo "NOTE: a DLL change needs a server restart to load."
