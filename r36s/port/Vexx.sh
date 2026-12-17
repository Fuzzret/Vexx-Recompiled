#!/bin/bash
# PortMaster launcher for Vexx - Recompiled.

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}

if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi

source $controlfolder/control.txt
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR="/$directory/ports/vexx"
CONFDIR="$GAMEDIR/conf"
mkdir -p "$CONFDIR"
cd "$GAMEDIR"

> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1

if [ ! -f "$GAMEDIR/Vexx/default.xbe" ]; then
  echo "Vexx game files not found. Copy your own disc's files into $GAMEDIR/Vexx/"
  pm_message "Copy your Vexx game files into ports/vexx/Vexx/ first." 2>/dev/null
  sleep 5
  pm_finish 2>/dev/null
  exit 1
fi

# The game reads the pad through SDL's game controller API.
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
# Libraries the firmware may lack ship next to the binary.
export LD_LIBRARY_PATH="$GAMEDIR/libs.aarch64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export VEXX_GAME_DIR="$GAMEDIR/Vexx"
export VEXX_CONFIG_DIR="$CONFDIR"
export VEXX_LOG_STDERR=1
# gptokeyb turns pad presses into key presses for its hotkeys; keep the
# keyboard from also driving the game, or every press would arrive twice.
export RECOMP_KEYBOARD=0

# Hotkey exit (Select+Start) through gptokeyb; the pad itself goes to SDL.
$GPTOKEYB "vexx" &
pm_platform_helper "$GAMEDIR/vexx" 2>/dev/null
./vexx

pm_finish
