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

# Not "vexx": the card's file system ignores case, and Vexx/ is the folder
# with the game's files.
if [ ! -f "$GAMEDIR/vexx.aarch64" ]; then
  echo "vexx.aarch64 is missing. Run VexxR36SBuilder.exe on a PC with this card in it; see $GAMEDIR/README.md"
  pm_message "The game is not built yet. Run VexxR36SBuilder.exe on a PC with this card in it." 2>/dev/null
  sleep 5
  pm_finish 2>/dev/null
  exit 1
fi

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
# Saves (the game's UDATA and TDATA folders) stay with the port on the SD
# card, so they travel with it and survive a firmware reflash.
export RECOMP_SAVE_DIR="$GAMEDIR/saves"
mkdir -p "$RECOMP_SAVE_DIR"
# The Xbox hard disk images are sparse files of several GB that stay almost
# empty. The ports partition is usually FAT or exFAT, where they would be
# written out in full, so they live on the Linux partition instead.
export VEXX_SYSTEM_DIR="$HOME/.local/share/vexx-recompiled"
# The game reads the pad itself through SDL, so no keyboard input.
export RECOMP_KEYBOARD=0

# No gptokeyb: its Select+Start hotkey kills the game, which can cut a save
# short. The game handles Select+Start itself (hold it for a second) and
# writes everything to the card before it exits.
chmod +x "$GAMEDIR/vexx.aarch64" 2>/dev/null
pm_platform_helper "$GAMEDIR/vexx.aarch64" 2>/dev/null

# Full clock speed while the game runs, and the old setting back afterwards:
# the usual governors answer a frame's short bursts too late. VEXX_GOVERNOR=0
# leaves the clocks alone (cooler, longer battery, slower).
GOVS=""
if [ "${VEXX_GOVERNOR:-1}" != "0" ]; then
  for g in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor /sys/class/devfreq/*gpu*/governor; do
    [ -f "$g" ] || continue
    old=$(cat "$g")
    if echo performance | $ESUDO tee "$g" >/dev/null 2>&1; then
      GOVS="$GOVS $g=$old"
    fi
  done
fi

./vexx.aarch64

for e in $GOVS; do
  echo "${e##*=}" | $ESUDO tee "${e%=*}" >/dev/null 2>&1
done

pm_finish
