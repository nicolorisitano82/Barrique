#!/bin/zsh
# Barrique.app/Contents/Resources/barrique.sh: runs Windows programs with the Wine in
# the bundle. Started by the native launcher (Contents/MacOS/barrique, launcher/main.m)
# for files opened in the Finder, a double click on the app, and terminal use.
# Everything that changes lives in one folder, ~/Library/Application Support/Barrique
# (prefix, logs); the bundle stays as signed.
#
#   barrique [program.exe [args...]]     no program: Wine's file manager
#   barrique --wine <wine command...>    any Wine command (winecfg, regedit, wineboot...)
#   barrique --d3d12 metal|vkd3d|off <game.exe>
#                                        Direct3D 12 for this program, however it is
#                                        started (Finder, Steam, Epic): metal is
#                                        Barrique's own backend (experimental, faster),
#                                        vkd3d goes through MoltenVK. DXMT's DXGI can't
#                                        serve Direct3D 12, so the program's Direct3D
#                                        10/11 uses wined3d. off: back to DXMT.
#
# Settings (environment, read once per run):
#   BARRIQUE_D3D=dxmt|wined3d   Direct3D 10/11 backend (default dxmt: over Apple's
#                               GL 2.1 wined3d only reaches level 9_3, tests/av/stress3d;
#                               32-bit programs have no DXMT and use wined3d anyway)
#   BARRIQUE_PREFIX=<dir>       another prefix (default <data>/prefix)
#   BARRIQUE_DATA=<dir>         another data folder (default ~/Library/Application Support/Barrique)
#   WINEMSYNC=0|1               in-process synchronization (msync, default 1): events,
#                               mutexes and waits in shared memory instead of wineserver
#                               round trips (Hogwarts Legacy ~20 -> 25-35 FPS); must be
#                               the same for every program sharing a wineserver
#   FEX_DISKCACHE=0|1           FEX keeps translated x86 code on disk (default 1), in
#                               the prefix (AppData/Local/fex-emu/DiskCache, 4 GB at most):
#                               the second time a program or game area runs it is not
#                               translated again (Firefox x64 36 s -> 27 s, less stutter)
set -e
APP=${0:A:h:h}
R=$APP/Resources/wine
DATA=${BARRIQUE_DATA:-$HOME/Library/Application Support/Barrique}
export WINEPREFIX=${BARRIQUE_PREFIX:-$DATA/prefix}
export WINE_HVF=1                                   # Windows code runs in the Hypervisor.framework VM
export BARRIQUE_D3D=${BARRIQUE_D3D:-dxmt}
export WINEMSYNC=${WINEMSYNC:-1}
export FEX_DISKCACHE=${FEX_DISKCACHE:-1}
export WINEDEBUG=${WINEDEBUG:--all}
mkdir -p "$DATA/logs"
log="$DATA/logs/barrique.log"
wine=$R/bin/wine
# prefix-defaults.reg is applied again when it changes (new font replacements,
# settings), so that data folders made by an older Barrique get them too
defaults=$R/share/barrique/prefix-defaults.reg
stamp=$WINEPREFIX/.barrique-defaults
sum=$(shasum $defaults | cut -c1-40)

if [[ ! -f $WINEPREFIX/system.reg ]]; then
    print "$(date '+%F %T') creating prefix $WINEPREFIX" >> $log
    mkdir -p "$WINEPREFIX"
    "$wine" wineboot -i >> $log 2>&1
    reg=$(mktemp -t barrique).reg
    cat $R/share/barrique/prefix-defaults.reg > $reg
    cat >> $reg <<'EOF'

; x86 code: FEX through WoW64 (32-bit) and ARM64EC (64-bit)
[HKEY_LOCAL_MACHINE\Software\Microsoft\Wow64\amd64]
@="libarm64ecfex.dll"

[HKEY_LOCAL_MACHINE\Software\Microsoft\Wow64\x86]
@="libwow64fex.dll"
EOF
    "$wine" regedit /S "$reg" >> $log 2>&1
    rm -f "$reg"
    # DXMT's winemetal.dll is not a Wine DLL: its system32 placeholder makes the
    # loader look for the builtin (lib/wine/dxmt, BARRIQUE_D3D=dxmt)
    cp $R/lib/wine/dxmt/aarch64-windows/winemetal.dll "$WINEPREFIX/drive_c/windows/system32/"
    "$R/bin/wineserver" -w
    print $sum > $stamp
fi
if [[ ! -f $stamp || $(<$stamp) != $sum ]]; then
    print "$(date '+%F %T') applying new prefix defaults" >> $log
    # a failure here must not stop the program from starting; retried next run
    if "$wine" regedit /S "$defaults" >> $log 2>&1; then
        "$R/bin/wineserver" -w
        print $sum > $stamp
    else
        print "$(date '+%F %T') prefix defaults not applied, retrying next run" >> $log
    fi
fi

if [[ $1 == --d3d12 ]]; then
    exe=${${3:-}##*[/\\]}
    if [[ $# != 3 || $2 != (metal|vkd3d|off) || ${exe:l} != *.exe ]]; then
        print -u2 "usage: barrique --d3d12 metal|vkd3d|off <game.exe>"
        exit 2
    fi
    key="HKCU\\Software\\Wine\\AppDefaults\\$exe\\Direct3D12"
    if ! "$wine" reg add "$key" /v backend /d $2 /f >> $log 2>&1; then
        print -u2 "could not write the setting, see $log"
        exit 1
    fi
    print "$exe: Direct3D 12 backend set to $2, used from its next start"
    exit 0
elif [[ $1 == --wine ]]; then
    shift
    exec "$wine" "$@"
elif [[ -n $1 ]]; then
    exec "$wine" start /unix "$@"
else
    exec "$wine" winefile
fi
