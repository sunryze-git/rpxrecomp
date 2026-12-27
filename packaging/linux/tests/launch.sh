#!/bin/bash
set -euo pipefail
phase=$1
app=$2
version=$3
fail() { echo "acceptance: $*" >&2; exit 1; }
[[ ! -e /nix && ! -e /usr/include/stdio.h ]] || fail "rootfs contains Nix or development headers"
for tool in cc gcc clang c++ g++ ld as make cargo rustc nix python3; do
    if command -v "$tool"; then fail "host fallback available: $tool"; fi
done
if touch "$app/.write-test" 2>/dev/null; then fail "package is writable"; fi
if [[ $phase == compile ]]; then
    export EXPECTED_ROOT="$app/usr/lib/cafe"
    exec "$app/AppRun"
fi

export DISPLAY=:91 QT_QPA_PLATFORM=xcb QSG_INFO=1 QML_IMPORT_TRACE=1
icds=(/usr/share/vulkan/icd.d/lvp*.json)
[[ -f ${icds[0]} ]] || fail "install Mesa lavapipe in the rootfs"
export VK_DRIVER_FILES="${icds[0]}"
Xvfb "$DISPLAY" -screen 0 1280x900x24 -nolisten tcp &
server=$!
for ((i=0; i<100; i++)); do
    xwininfo -root >/dev/null 2>&1 && break
    kill -0 "$server" || fail "private X server exited"
    sleep .1
done
xwininfo -root >/dev/null || fail "private X server unavailable"
log=/tmp/cafe.log
launcher="$app/AppRun"
if [[ -f "$app/Cafe Release.AppImage" ]]; then
    export APPIMAGE_EXTRACT_AND_RUN=1
    launcher="$app/Cafe Release.AppImage"
fi
[[ $("$launcher" --version) == "Cafe $version" ]] || fail "it is not version $version"
[[ $("$launcher" --cli run --version) == "rpx-runtime $version" ]] || fail "wrong standalone runtime"
[[ $("$launcher" --cli console --help) == *"rpxrecomp console status"* ]] || fail "missing console services"
if [[ $phase == first ]]; then
    # Without a driver Cafe says why, in the log and in a message that needs none.
    VK_DRIVER_FILES=/nonexistent "$launcher" >"$log" 2>&1 &
    pid=$!
    for ((i=0; i<300; i++)); do
        kill -0 "$pid" || fail "no message about the missing Vulkan driver"
        if grep -q 'Map State: IsViewable' < <(xwininfo -name Cafe 2>/dev/null); then break; fi
        sleep .1
    done
    ((i < 300)) || fail "no message about the missing Vulkan driver"
    grep -q 'Cafe could not start Vulkan' "$log" || fail "no reason for the missing window"
    kill "$pid"
    wait "$pid" || [[ $? == 143 ]]
fi
"$launcher" >"$log" 2>&1 &
pid=$!
trap 'if (( $? )); then tail -100 "$log" >&2; fi' EXIT
settings="$XDG_CONFIG_HOME/cafe/cafe.conf"
for ((i=0; i<300; i++)); do
    kill -0 "$pid" || fail "Cafe exited during startup"
    if grep -q 'Map State: IsViewable' < <(xwininfo -name Cafe 2>/dev/null) &&
       grep -q 'SetupGuide.qml' "$log" && [[ -s $settings ]]; then break; fi
    sleep .1
done
((i < 300)) || fail "no mapped Cafe window, setup guide trace or settings file"
grep -qi vulkan "$log" || fail "no Vulkan initialization trace"
sleep 1
kill -0 "$pid" || fail "Cafe exited after showing its window"
kill "$pid"
wait "$pid" || [[ $? == 143 ]]
kill "$server"
if [[ $phase == first ]]; then
    grep -q '^mode=' "$settings" || fail "missing first-run preferences"
    printf '\n[display]\nsharp=true\n' >>"$settings"
else
    # The migration proves that the new location read the previous profile.
    grep -q '^scaling=0$' "$settings" || fail "preference migration missing"
    cd "$HOME"
    sha256sum --check persisted.sha256
fi
