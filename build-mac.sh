#!/bin/bash
# build-mac.sh - Dungeon Siege, static recompilation, start to finish on an
# Apple silicon Mac. build.ps1's Mac twin.
#
#   1. Checks what the build needs: the Xcode command line tools, Homebrew
#      with cmake, ninja, pkgconf, sdl2, sdl2_ttf and ffmpeg (and innoextract,
#      to unpack the installer), and a Python 3.10+ with pefile and capstone
#      in pcrecomp/.venv. What Homebrew and pip can get, it gets, and it offers
#      to get Homebrew (--check: it only says; --no-deps: it stops instead).
#   2. Finds your game: --game DIR, else extract/gog, else a "Dungeon Siege"
#      folder beside this script, else the GOG installer
#      (setup_dungeon_siege_*.exe and its .bin) in cd/, beside this script or
#      in Downloads, unpacked into extract/gog with innoextract (never run).
#   3. Recompiles DungeonSiege.exe to C and builds the native program:
#      rebase -> catalog -> lift -> build. A stage whose inputs have not
#      changed since its last run is skipped (--force redoes them all).
#   4. Checks the program: it maps the game and answers every import.
#   5. Makes "Dungeon Siege.app" in ds-recomp/build-mac, the game inside it;
#      --install copies it to /Applications (--install-dir DIR: elsewhere).
#
# Nothing of the game is downloaded or uploaded: the C is made from your copy
# and stays on this Mac. Homebrew and pip fetch only the build tools.
#
#   ./build-mac.sh                     find or unpack the game, build, make the .app
#   ./build-mac.sh --check             what is there and what is missing, nothing else
#   ./build-mac.sh --game DIR          the game's folder (DungeonSiege.exe and Resources/)
#   ./build-mac.sh --installer FILE    a GOG setup_dungeon_siege_*.exe to unpack
#   ./build-mac.sh --install           also copy the .app into /Applications
#   ./build-mac.sh --install-dir DIR   ...or into DIR
#   ./build-mac.sh --link              the .app links the game's folder instead of holding a copy
#   ./build-mac.sh --run               start the game when it is built
#   ./build-mac.sh --force             redo every stage
#   ./build-mac.sh --debug             a Debug build
#   ./build-mac.sh --no-deps           install nothing; stop if something is missing
#   ./build-mac.sh --allow-unknown-exe build from an exe that is not the known GOG 1.11.1 one
#
# (macOS's own bash is 3.2: this script keeps to it.)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
PROJ="$ROOT/ds-recomp"
PCRECOMP="$ROOT/pcrecomp"
WORK="$PROJ/work"
LOGS="$WORK/logs"
BUILD_DIR="$PROJ/build-mac"
VENV="$PCRECOMP/.venv"
EXE_NAME=DungeonSiege.exe
KNOWN_SHA=41f14b145e030f2decd95e9f434ccd1de0729ba13d1c5628c4bd9536ee938a02   # GOG 1.11.1 build 52932 (game id 1185868626)
GOG_ICON=goggame-1185868626.ico
APP_NAME="Dungeon Siege"
APP="$BUILD_DIR/$APP_NAME.app"
MIN_FREE_GB=4           # the unpacked game (1.1 GB), the C (0.2 GB), the build (0.6 GB), room

GAME_ARG="" INSTALLER_ARG="" CHECK_ONLY=0 NO_DEPS=0 FORCE=0 BUILD_TYPE=RelWithDebInfo
INSTALL=0 INSTALL_DIR=/Applications LINK=0 RUN=0 ALLOW_UNKNOWN=0

usage() { sed -n '2,/^# (macOS/p' "$0" | sed -e 's/^# \{0,1\}//' -e '$d'; }
while [ $# -gt 0 ]; do
    case "$1" in
        --game) GAME_ARG="${2:?--game needs a folder}"; shift ;;
        --installer) INSTALLER_ARG="${2:?--installer needs a file}"; shift ;;
        --check) CHECK_ONLY=1 ;;
        --no-deps) NO_DEPS=1 ;;
        --force) FORCE=1 ;;
        --debug) BUILD_TYPE=Debug ;;
        --install) INSTALL=1 ;;
        --install-dir) INSTALL=1; INSTALL_DIR="${2:?--install-dir needs a folder}"; shift ;;
        --link) LINK=1 ;;
        --run) RUN=1 ;;
        --allow-unknown-exe) ALLOW_UNKNOWN=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "build-mac.sh: unknown option $1 (--help lists them)" >&2; exit 2 ;;
    esac
    shift
done

# ----------------------------------------------------------------- output
if [ -t 1 ]; then C_STEP=$'\033[36m' C_OK=$'\033[32m' C_WARN=$'\033[33m' C_BAD=$'\033[31m' C_DIM=$'\033[90m' C_END=$'\033[0m'
else C_STEP="" C_OK="" C_WARN="" C_BAD="" C_DIM="" C_END=""; fi
step() { printf '\n%s== %s%s\n' "$C_STEP" "$1" "$C_END"; }
ok()   { printf '  %s[ ok ]%s %s\n' "$C_OK" "$C_END" "$1"; }
warn() { printf '  %s[warn]%s %s\n' "$C_WARN" "$C_END" "$1"; }
bad()  { printf '  %s[MISS]%s %s\n' "$C_BAD" "$C_END" "$1"; }
info() { printf '         %s%s%s\n' "$C_DIM" "$1" "$C_END"; }
die()  { printf '\n%serror:%s %s\n' "$C_BAD" "$C_END" "$1" >&2; exit 1; }

sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }

# --------------------------------------------------------- the game folder
valid_game() { [ -n "$1" ] && [ -f "$1/$EXE_NAME" ] && [ -d "$1/Resources" ]; }

find_installer() {
    if [ -n "$INSTALLER_ARG" ]; then
        [ -f "$INSTALLER_ARG" ] || die "$INSTALLER_ARG: no such file"
        (cd "$(dirname "$INSTALLER_ARG")" && printf '%s/%s\n' "$(pwd)" "$(basename "$INSTALLER_ARG")")
        return 0
    fi
    local f
    for f in "$ROOT"/cd/setup_dungeon_siege_*.exe "$ROOT"/setup_dungeon_siege_*.exe "$HOME"/Downloads/setup_dungeon_siege_*.exe; do
        [ -f "$f" ] && { printf '%s\n' "$f"; return 0; }
    done
    return 1
}

GAME=""
resolve_game() {
    if [ -n "$GAME_ARG" ]; then
        [ -d "$GAME_ARG" ] || die "$GAME_ARG: no such folder"
        GAME="$(cd "$GAME_ARG" && pwd)"
        valid_game "$GAME" || die "$GAME has no $EXE_NAME and Resources folder"
        return 0
    fi
    local d
    for d in "$ROOT/extract/gog" "$ROOT/Dungeon Siege"; do
        if valid_game "$d"; then GAME="$(cd "$d" && pwd)"; info "the game: $GAME"; return 0; fi
    done
    return 1
}

# ---------------------------------------------------------------- the tools
BREW=""
find_brew() {
    local b
    for b in "$(command -v brew 2>/dev/null || true)" /opt/homebrew/bin/brew /usr/local/bin/brew; do
        if [ -n "$b" ] && [ -x "$b" ]; then BREW="$b"; eval "$("$BREW" shellenv)"; return 0; fi
    done
    return 1
}

# A Python 3.10+ to make the venv with (not the venv's own).
BASE_PY=""
find_python() {
    local c p
    for c in python3.13 python3.12 python3.11 python3.10 python3 /opt/homebrew/bin/python3 /usr/local/bin/python3; do
        p="$(command -v "$c" 2>/dev/null || true)"
        [ -n "$p" ] || continue
        if "$p" -c 'import sys; sys.exit(sys.version_info < (3, 10))' >/dev/null 2>&1; then BASE_PY="$p"; return 0; fi
    done
    return 1
}
venv_ok() { [ -x "$VENV/bin/python" ] && "$VENV/bin/python" -c 'import sys, pefile, capstone; sys.exit(sys.version_info < (3, 10))' >/dev/null 2>&1; }

MISSING_FORMULAS=""
NEED_VENV=0
NEED_BASE=""            # clt, brew: what has an installer of its own
BLOCKED=0
check_requirements() {
    step 'Requirements'
    MISSING_FORMULAS="" NEED_VENV=0 NEED_BASE="" BLOCKED=0

    if [ "$(uname -s)" != Darwin ]; then die "this is the Mac build; on Windows use build.cmd"; fi
    if [ "$(uname -m)" = arm64 ]; then ok "macOS $(sw_vers -productVersion) on Apple silicon"
    else bad "an Apple silicon Mac (this terminal runs as $(uname -m))"; info 'the program is built for arm64 only'; BLOCKED=1; fi

    if xcrun --find clang >/dev/null 2>&1; then ok "Xcode command line tools ($(xcrun --find clang))"
    else bad 'Xcode command line tools'; info 'fix: xcode-select --install'; NEED_BASE=clt; fi

    if find_brew; then ok "Homebrew ($BREW)"
    else bad 'Homebrew'; info 'fix: install it from https://brew.sh'; NEED_BASE=brew; fi

    # the build: cmake, ninja, pkg-config, SDL2 and SDL2_ttf (window, sound,
    # input, text), ffmpeg (music, voices, videos)
    local what kind formula
    while read -r what kind formula; do
        if [ "$kind" = cmd ]; then
            if command -v "$what" >/dev/null 2>&1; then ok "$what"; continue; fi
        elif command -v pkg-config >/dev/null 2>&1 && pkg-config --exists "$what" 2>/dev/null; then
            ok "$what $(pkg-config --modversion "$what")"; continue
        fi
        bad "$what"
        case " $MISSING_FORMULAS " in *" $formula "*) ;; *) MISSING_FORMULAS="$MISSING_FORMULAS $formula" ;; esac
    done <<'EOF'
cmake cmd cmake
ninja cmd ninja
pkg-config cmd pkgconf
sdl2 pc sdl2
SDL2_ttf pc sdl2_ttf
libavformat pc ffmpeg
libavcodec pc ffmpeg
libswresample pc ffmpeg
EOF

    # the lift: Python 3.10+ with pefile and capstone, in pcrecomp/.venv
    if venv_ok; then ok "pcrecomp/.venv: $("$VENV/bin/python" --version 2>&1), pefile, capstone"
    else
        NEED_VENV=1
        if find_python; then warn "pcrecomp/.venv with pefile and capstone: not yet (made from $BASE_PY, $("$BASE_PY" --version 2>&1))"
        else bad 'Python 3.10 or later'; MISSING_FORMULAS="$MISSING_FORMULAS python@3.12"; fi
    fi

    # the game
    if resolve_game; then
        check_exe "$GAME"
    else
        local inst
        if inst="$(find_installer)"; then
            if command -v innoextract >/dev/null 2>&1; then ok "GOG installer $(basename "$inst") (unpacked with innoextract)"
            else ok "GOG installer $(basename "$inst")"; bad 'innoextract, to unpack it'; MISSING_FORMULAS="$MISSING_FORMULAS innoextract"; fi
            if ! ls "${inst%.exe}"*.bin >/dev/null 2>&1; then
                bad "the installer's second file, $(basename "${inst%.exe}")-1.bin"
                info 'fix: download it from GOG too, and put it beside the .exe'
                BLOCKED=1
            fi
        else
            bad "the game: GOG's installer is not in Downloads or beside this script"
            info 'fix: download the offline installer from your GOG library (both files,'
            info '     setup_dungeon_siege_*.exe and its -1.bin) and run this again,'
            info '     or name an installed copy: --game "<folder with DungeonSiege.exe>"'
            BLOCKED=1
        fi
    fi

    # room for the C and the build, and the game if it is still to be unpacked
    local free_kb need_gb=$MIN_FREE_GB
    [ -n "$GAME" ] && need_gb=$((MIN_FREE_GB - 1))
    free_kb=$(df -k "$ROOT" | awk 'NR == 2 { print $4 }')
    if [ "$free_kb" -ge $((need_gb * 1024 * 1024)) ]; then ok "$((free_kb / 1024 / 1024)) GB free beside the project"
    else bad "$need_gb GB free beside the project for the C and the build (have $((free_kb / 1024 / 1024)) GB)"; BLOCKED=1; fi

    MISSING_FORMULAS="${MISSING_FORMULAS# }"
    if [ "$BLOCKED" = 1 ] || [ -n "$NEED_BASE$MISSING_FORMULAS" ]; then
        printf '\n'
        [ -n "$MISSING_FORMULAS" ] && info "Homebrew gets: brew install $MISSING_FORMULAS"
        return 1
    fi
    printf '\n  %severything needed is here.%s\n' "$C_OK" "$C_END"
    return 0
}

# The exe the lift reads: build.ps1 keeps the original beside an installed
# recompiled one (tools/rebase.py takes it the same way).
game_exe() { if [ -f "$1/DungeonSiege.original.exe" ]; then printf '%s\n' "$1/DungeonSiege.original.exe"; else printf '%s\n' "$1/$EXE_NAME"; fi; }

check_exe() {           # game folder
    local h
    if [ -f "$1/DungeonSiege.original.exe" ]; then
        bad "$1 has this project's Windows program in it"
        info 'the Mac program reads the original DungeonSiege.exe at run time; put it back first'
        info '(build.cmd -Restore, on the PC), or name a folder with the original game: --game DIR'
        BLOCKED=1
        return 0
    fi
    h="$(sha256 "$(game_exe "$1")")"
    if [ "$h" = "$KNOWN_SHA" ]; then ok "$EXE_NAME is the known GOG 1.11.1 build"
    elif [ "$ALLOW_UNKNOWN" = 1 ]; then warn "$EXE_NAME is not the known build (sha256 $h); --allow-unknown-exe given"
    else
        bad "$EXE_NAME is not the known GOG 1.11.1 (52932) build (sha256 $h)"
        info 'this project was made with that build; --allow-unknown-exe tries anyway (addresses may differ)'
        BLOCKED=1
    fi
}

# Yes, unless the answer starts with an n. Without a keyboard: no.
ask() {
    local answer
    [ -t 0 ] && [ -t 1 ] || return 1
    printf '\n  %s [Y/n] ' "$1"
    read -r answer || return 1
    case "$answer" in [nN]*) return 1 ;; esac
}

# Homebrew's own installer asks for the Mac's password itself (this script never
# does), and gets Apple's command line tools too where they are missing.
get_base() {
    if [ "$NEED_BASE" = brew ]; then
        ask 'Get Homebrew now, with its own installer? It asks for your Mac password.' ||
            die 'Homebrew is needed: install it from https://brew.sh, then run this again'
        step "Homebrew's installer (https://brew.sh)"
        /bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)" ||
            die "Homebrew's installer did not finish (above)"
    else
        ask "Open Apple's installer for the command line tools now?" ||
            die 'the Xcode command line tools are needed: xcode-select --install, then run this again'
        xcode-select --install 2>/dev/null || true
        info 'click Install in the window that has opened; this goes on by itself afterwards (Ctrl+C stops it)'
        until xcrun --find clang >/dev/null 2>&1; do sleep 5; done
    fi
}

install_missing() {
    step 'Getting what is missing'
    if [ -n "$MISSING_FORMULAS" ]; then
        info "brew install $MISSING_FORMULAS"
        # shellcheck disable=SC2086  # a list of formulas
        "$BREW" install $MISSING_FORMULAS || die 'brew install failed (above)'
        hash -r
    fi
}

make_venv() {
    find_python || die 'no Python 3.10+ (brew install python@3.12)'
    step 'The Python tools (pcrecomp/.venv)'
    if [ ! -x "$VENV/bin/python" ]; then
        info "$BASE_PY -m venv pcrecomp/.venv"
        "$BASE_PY" -m venv "$VENV" || die "could not make $VENV"
    fi
    info 'pip install -r pcrecomp/requirements.txt (pefile, capstone)'
    "$VENV/bin/python" -m pip install --disable-pip-version-check -q -r "$PCRECOMP/requirements.txt" ||
        die 'pip install failed (above)'
    venv_ok || die "$VENV still has no pefile and capstone"
    ok "pcrecomp/.venv: $("$VENV/bin/python" --version 2>&1), pefile, capstone"
}

unpack_installer() {
    local inst out
    inst="$(find_installer)" || die 'no installer'
    out="$ROOT/extract/gog"
    step "Unpacking $(basename "$inst")"
    mkdir -p "$ROOT/extract"
    rm -rf "$out.partial"
    info "innoextract -> extract/gog (log: extract/innoextract.log)"
    innoextract --language en-US -d "$out.partial" "$inst" > "$ROOT/extract/innoextract.log" 2>&1 ||
        { tail -15 "$ROOT/extract/innoextract.log"; die 'innoextract failed; see extract/innoextract.log'; }
    valid_game "$out.partial" || die "the installer held no $EXE_NAME and Resources (see extract/innoextract.log)"
    rm -rf "$out"
    mv "$out.partial" "$out"
    GAME="$out"
    ok "unpacked to $GAME"
    check_exe "$GAME"
    [ "$BLOCKED" = 0 ] || die "the installer's $EXE_NAME is not the known build"
}

# --------------------------------------------------------------- the stages
# A stage is skipped when its stamp holds the same key as now: the hashes of
# its inputs. The keys chain (each stage's key holds the one before), so a new
# exe or a new toolkit redoes everything after it.
tree_key() {
    local p
    {
        for p in "$@"; do
            if [ -d "$p" ]; then
                find "$p" -type f \( -name '*.py' -o -name '*.c' -o -name '*.h' -o -name '*.cmake' \
                    -o -name '*.json' -o -name '*.txt' -o -name '*.m' \) \
                    -not -path '*/__pycache__/*' -not -path '*/.venv/*' -print0
            elif [ -f "$p" ]; then
                printf '%s\0' "$p"
            fi
        done
    } | LC_ALL=C sort -z | xargs -0 shasum -a 256 |
        sed -e "s#  $ROOT/#  #" -e 's#  /.*/#  #' | shasum -a 256 | cut -d' ' -f1   # the game's exe: its name, not where it is
}

stage() {               # name key output command...
    local name=$1 key=$2 out=$3 stamp log t0
    shift 3
    stamp="$WORK/mac-$name.stamp" log="$LOGS/$name.log"
    if [ "$FORCE" = 0 ] && [ -e "$out" ] && [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$key" ]; then
        ok "$name: up to date, skipped"
        return 0
    fi
    info "$name ... (log: ${log#$ROOT/})"
    t0=$SECONDS
    rm -f "$stamp"
    if ! "$@" > "$log" 2>&1; then
        tail -25 "$log" | sed 's/^/         /'
        die "$name failed; the whole log is $log"
    fi
    [ -e "$out" ] || die "$name made no $out; see $log"
    printf '%s\n' "$key" > "$stamp"
    ok "$name: done in $((SECONDS - t0)) s"
}

PY="$VENV/bin/python"
run_rebase()  { cd "$PROJ" && DS_GAME="$GAME" PCRECOMP="$PCRECOMP" "$PY" -I tools/rebase.py; }
run_catalog() { cd "$PROJ" && PCRECOMP="$PCRECOMP" "$PY" -I tools/catalog.py --force; }
run_lift()    { cd "$PROJ" && PCRECOMP="$PCRECOMP" "$PY" -I run_lift.py; }
run_build() {
    cd "$PROJ"
    # configuring again is quick, and finds libraries that were not there the
    # last time (ffmpeg) or that Homebrew has moved since
    if [ -f "$BUILD_DIR/CMakeCache.txt" ] && ! grep -q "^CMAKE_BUILD_TYPE:STRING=$BUILD_TYPE\$" "$BUILD_DIR/CMakeCache.txt"; then
        rm -f "$BUILD_DIR/CMakeCache.txt" "$BUILD_DIR/build.ninja"
    fi
    cmake -S "$PROJ" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE="$BUILD_TYPE" && cmake --build "$BUILD_DIR"
}

build_all() {
    step 'Recompiling'
    mkdir -p "$LOGS"
    local toolkit k_rebase k_catalog k_lift
    toolkit="$(tree_key "$PCRECOMP/tools")"
    k_rebase="$(tree_key "$(game_exe "$GAME")" "$PROJ/tools/rebase.py")"
    k_catalog="$k_rebase$(tree_key "$PROJ/tools/catalog.py" "$PROJ/tools/seeds")$toolkit"
    k_lift="$k_catalog$(tree_key "$PROJ/run_lift.py")"
    stage rebase "$k_rebase" "$WORK/rebased/$EXE_NAME" run_rebase
    stage catalog "$k_catalog" "$WORK/$EXE_NAME.functions.json" run_catalog
    stage lift "$k_lift" "$PROJ/src/recomp/gen/recomp_dispatch.c" run_lift
    # the build is always run: ninja does only what changed
    local log="$LOGS/build.log" t0=$SECONDS
    info "build ($BUILD_TYPE) ... (log: ${log#$ROOT/})"
    if ! (run_build) > "$log" 2>&1; then
        grep -E 'error|Error' "$log" | head -20 | sed 's/^/         /'
        tail -10 "$log" | sed 's/^/         /'
        die "the build failed; the whole log is $log"
    fi
    [ -x "$BUILD_DIR/DungeonSiege" ] || die "the build made no $BUILD_DIR/DungeonSiege; see $log"
    ok "build: done in $((SECONDS - t0)) s ($(du -h "$BUILD_DIR/DungeonSiege" | cut -f1 | tr -d ' ') program)"
    if [ -f "$WORK/lift_stats.json" ]; then
        info "$("$PY" -I -c 'import json, sys; s = json.load(open(sys.argv[1]))[sys.argv[2]]; print("lifted %s functions, %s lift errors, %s files" % (s.get("lifted"), s.get("errors"), s.get("files")))' "$WORK/lift_stats.json" "$EXE_NAME" 2>/dev/null || true)"
    fi
}

check_program() {
    step 'Checking the program'
    local out
    if ! out="$("$BUILD_DIR/DungeonSiege" --dry-run --game "$GAME" 2>&1)"; then
        printf '%s\n' "$out" | sed 's/^/         /'
        die 'the program did not map the game and answer every import (above)'
    fi
    printf '%s\n' "$out" | grep -E '^  mapped|imports' | sed -e 's/^ */         /' || true
    ok 'it maps the game and answers every import'
}

# ------------------------------------------------------------------ the app
clone() {               # a folder or a file: an APFS clone where it can be, which takes no space
    if [ -d "$1" ]; then
        cp -c -R "$1/" "$2" 2>/dev/null || { rm -rf "$2"; cp -R "$1/" "$2"; }
    else
        cp -c "$1" "$2" 2>/dev/null || cp "$1" "$2"
    fi
}

make_icon() {           # GOG's icon for the game (256 pixels), else the exe's own (48)
    local ico="" d set="$BUILD_DIR/icon.iconset" n
    for d in "$GAME" "$GAME/app"; do
        [ -f "$d/$GOG_ICON" ] && { ico="$d/$GOG_ICON"; break; }
    done
    if [ -z "$ico" ]; then
        (cd "$PROJ" && "$PY" -I tools/resources.py) >/dev/null 2>&1 || return 1
        ico="$WORK/DungeonSiege.ico"
        [ -f "$ico" ] || return 1
    fi
    rm -rf "$set"
    mkdir -p "$set"
    sips -s format png "$ico" --out "$BUILD_DIR/icon.png" >/dev/null 2>&1 || return 1
    for n in 16 32 128 256; do
        sips -z $n $n "$BUILD_DIR/icon.png" --out "$set/icon_${n}x$n.png" >/dev/null 2>&1 || return 1
        [ $n = 256 ] || sips -z $((n * 2)) $((n * 2)) "$BUILD_DIR/icon.png" --out "$set/icon_${n}x$n@2x.png" >/dev/null 2>&1 || return 1
    done
    iconutil -c icns "$set" -o "$1" >/dev/null 2>&1 || return 1
    rm -rf "$set" "$BUILD_DIR/icon.png"
}

make_app() {
    step 'The app'
    local macos="$APP/Contents/MacOS" res="$APP/Contents/Resources" icon_key="" minos
    if [ -e "$APP" ] && [ ! -x "$macos/DungeonSiege" ]; then die "$APP is there and is not this build's: not touching it"; fi
    if pgrep -f "$macos/DungeonSiege" >/dev/null 2>&1; then die 'the game is running from that .app; quit it first'; fi
    rm -rf "$APP"
    mkdir -p "$macos" "$res"
    clone "$BUILD_DIR/DungeonSiege" "$macos/DungeonSiege"
    if [ "$LINK" = 1 ]; then ln -s "$GAME" "$res/game"; else clone "$GAME" "$res/game" || die "copying the game into the .app failed"; fi
    if make_icon "$res/DungeonSiege.icns"; then icon_key='<key>CFBundleIconFile</key><string>DungeonSiege.icns</string>'
    else warn 'no icon could be made: the .app has the plain one'; fi
    minos="$(otool -l "$BUILD_DIR/DungeonSiege" | awk '$1 == "minos" { print $2; exit }')"
    # Multiplayer needs the network: macOS asks the player, once, with these words.
    cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>$APP_NAME</string>
  <key>CFBundleDisplayName</key><string>$APP_NAME</string>
  <key>CFBundleExecutable</key><string>DungeonSiege</string>
  <key>CFBundleIdentifier</key><string>local.pcrecomp.dungeonsiege</string>
  $icon_key
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleShortVersionString</key><string>1.11.1</string>
  <key>CFBundleVersion</key><string>$(date +%Y%m%d.%H%M)</string>
  <key>LSMinimumSystemVersion</key><string>${minos:-14.0}</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.role-playing-games</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSLocalNetworkUsageDescription</key><string>For multiplayer: to find games on your network, and to let others join yours.</string>
  <key>NSHumanReadableCopyright</key><string>Built from your own copy of the game, for you: not for sharing.</string>
</dict>
</plist>
EOF
    plutil -lint -s "$APP/Contents/Info.plist" || die "$APP/Contents/Info.plist is not right (above)"
    codesign --force --sign - "$APP" > "$LOGS/app.log" 2>&1 || warn "not signed as a whole: $(tail -1 "$LOGS/app.log")"
    ok "$APP"
    if [ "$LINK" = 1 ]; then info "it links the game at $GAME: keep that folder where it is"
    else info "the game is inside it"; fi
}

install_app() {
    step "Installing into $INSTALL_DIR"
    local dest="$INSTALL_DIR/$APP_NAME.app" need_kb free_kb
    mkdir -p "$INSTALL_DIR" 2>/dev/null || die "cannot make $INSTALL_DIR"
    if [ -e "$dest" ] && [ ! -x "$dest/Contents/MacOS/DungeonSiege" ]; then
        die "$dest is there and is not this build's .app: not touching it"
    fi
    if pgrep -f "$dest/Contents/MacOS/DungeonSiege" >/dev/null 2>&1; then die 'the game is running from there; quit it first'; fi
    if [ "$(stat -f %d "$APP")" = "$(stat -f %d "$INSTALL_DIR")" ]; then
        # the same disk: an APFS clone, which takes no space
        rm -rf "$dest"
        cp -c -R "$APP" "$dest" 2>/dev/null || { rm -rf "$dest"; ditto "$APP" "$dest"; } || die "copying to $dest failed"
    else
        need_kb=$(du -sk "$APP" | cut -f1)
        free_kb=$(df -k "$INSTALL_DIR" | awk 'NR == 2 { print $4 }')
        if [ -e "$dest" ]; then free_kb=$((free_kb + $(du -sk "$dest" | cut -f1))); fi
        if [ "$free_kb" -lt $((need_kb + 1024 * 1024)) ]; then
            die "$INSTALL_DIR has $((free_kb / 1024)) MB free; the .app needs $((need_kb / 1024)) MB and 1 GB to spare (--link makes a small one)"
        fi
        rm -rf "$dest"
        info "copying $((need_kb / 1024)) MB ..."
        ditto "$APP" "$dest" || die "copying to $dest failed"
    fi
    ok "$dest"
}

# ------------------------------------------------------------------- main
printf 'Dungeon Siege - static recompilation for macOS\n'

if ! check_requirements; then
    [ "$CHECK_ONLY" = 1 ] && exit 1
    [ "$BLOCKED" = 1 ] && die 'requirements missing (above) that this script cannot get by itself'
    [ "$NO_DEPS" = 1 ] && die 'requirements missing (above); --no-deps given'
    if [ -n "$NEED_BASE" ]; then
        get_base
        check_requirements || true
        [ -z "$NEED_BASE" ] || die 'still missing something (above)'
    fi
    if [ -n "$MISSING_FORMULAS" ]; then
        install_missing
        check_requirements || die 'still missing something (above)'
    fi
fi
[ "$CHECK_ONLY" = 1 ] && exit 0

if [ "$NEED_VENV" = 1 ]; then
    [ "$NO_DEPS" = 1 ] && die 'pcrecomp/.venv is missing; --no-deps given'
    make_venv
fi
[ -n "$GAME" ] || unpack_installer

build_all
check_program
make_app
[ "$INSTALL" = 1 ] && install_app

step 'Done'
TARGET_APP="$APP"
[ "$INSTALL" = 1 ] && TARGET_APP="$INSTALL_DIR/$APP_NAME.app"
info "play:      open \"$TARGET_APP\""
info "keys:      F11 or Option+Return for full screen"
info "saves:     ~/Library/Application Support/Dungeon Siege Recompiled"
if [ "$RUN" = 1 ]; then open "$TARGET_APP"
elif [ -t 1 ]; then
    open -R "$TARGET_APP" 2>/dev/null || true
    info 'Finder shows it: double-click it to play, or drag it to Applications first'
fi
exit 0
