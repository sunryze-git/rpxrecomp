#!/usr/bin/env bash
# setup.sh [options]
#
# Builds the recompiler, host runtime, IOSU processes, root, and system title bundles from local
# console dumps (default: build/dumps/console) or installed titles into build/recomp, and
# initializes the virtual NAND if it does not exist yet.
#
# Options:
#   --pull               Pull fresh system files from a live console via cafe-debug first
#   --tickets            Only add the game tickets of the dumps, or with --pull of the console, to the NAND
#   --console <address>  Console address for --pull (passed to cafe-debug)
#   --otp <file>         Download the newest system titles and firmware from Nintendo's update server into the
#                        dumps first, decrypted with the keys in this dump of your console's OTP memory
#   --region <name>      Console region for --otp: jpn, usa or eur (default: that of the dump's Menu)
#   --dumps <dir>        Dumps directory containing storage_mlc01/ and system/
#   --fw <file>          Decrypted fw.img body for IOSU (default: build/dumps/fw/fw-body.bin)
#   --out <dir>          Output tree (default: build/recomp)
#   --nand <dir>         Virtual NAND path (default: $RECOMP_NAND or ~/.local/share/rpxrecomp/nand)
#   --title <name>       Build the named bundle(s) and the Menu; may be repeated
#   --skip <name>        Leave this part as it is: iosu, root, menu or a bundle; may be repeated. Not
#                        together with --title or --only for the same one
#   --part <name>        Build exactly these parts (iosu, root or an app); may be repeated
#   --only <name>        Rebuild just this bundle on an existing setup, retaining intermediates
#   --keep-build         Keep intermediate generated code and object files in each bundle
#   --no-build           Stop after pulling/initializing the NAND
#   --jobs <n>           Parallel build jobs (default: $JOBS or capped by available RAM)
#
# Environment: CAFE_DEBUG (default: cafe-debug), RECOMP_NAND, FW_BODY, JOBS. RPX_SKIP_HOST=1 keeps the
# host runtime that is there, as Cafe does while it is open.
#
# In a packaged Cafe the recompiler and the runtime are ready and the compiler is included. There, --dumps
# and --fw default to dumps/console and dumps/fw/fw-body.bin in ~/.local/share/rpxrecomp, and --out to
# $CAFE_BUILD_ROOT or ~/.cache/rpxrecomp/recomp.
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# A package holds the finished recompiler (runtime/package.h).
packaged=0
if [[ -f $repo/bin/rpxrecomp && ! -e $repo/Cargo.toml ]]; then
    packaged=1
    # The launcher can name the package by a link.
    repo=${CAFE_PACKAGE_ROOT:-$repo}
    export CAFE_PACKAGE_ROOT=$repo PATH=$repo/toolchain/bin:$PATH RPX_SKIP_HOST=1
elif [[ -z ${RECOMP_IN_SHELL-} ]] && { [[ -z ${RPX_SETUP_TOOL-} ]] || command -v nix >/dev/null; }; then
    exec "$repo/scripts/shell.sh" "$0" "$@"
fi

pull=0
tickets=0
cli=("${CAFE_DEBUG:-cafe-debug}")
otp=
region_option=()
dumps=
# As the XDG specification has it, a relative path does not count.
data=${XDG_DATA_HOME-}
[[ $data == /* ]] || data=$HOME/.local/share
data+=/rpxrecomp
local_dumps=$repo/build/dumps
out=${CAFE_BUILD_ROOT:-$repo/build/recomp}
if ((packaged)); then
    local_dumps=$data/dumps
    cache=${XDG_CACHE_HOME-}
    [[ $cache == /* ]] || cache=$HOME/.cache
    out=${CAFE_BUILD_ROOT:-$cache/rpxrecomp/recomp}
fi
fw_body=${FW_BODY:-$local_dumps/fw/fw-body.bin}
nand=${RECOMP_NAND:-$data/nand}
build=1
keep_flag=()
jobs=${JOBS:-}
only=0
selected_titles=()
parts=()
skipped=()

while (($#)); do
    case $1 in
        --pull) pull=1; shift ;;
        --tickets) tickets=1; shift ;;
        --console) cli+=(--console "$2"); shift 2 ;;
        --otp) otp=${2:?--otp needs a file}; shift 2 ;;
        --region) region_option=(--region "${2:?--region needs a name}"); shift 2 ;;
        --dumps) dumps=$2; shift 2 ;;
        --fw) fw_body=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --nand) nand=$2; shift 2 ;;
        --part) parts+=("${2:?--part needs a name}"); shift 2 ;;
        --only) only=1; keep_flag=(--keep-build); selected_titles+=("$2"); shift 2 ;;
        --skip) skipped+=("$2"); shift 2 ;;
        --title) selected_titles+=("$2"); shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --keep-build) keep_flag=(--keep-build); shift ;;
        --no-build) build=0; shift ;;
        -h|--help)
            sed -n '2,33p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *) echo "usage: setup.sh [--pull [--console <addr>]] [--tickets] [--otp <file> [--region <name>]] [--dumps <dir>] [--fw <file>] [--out <dir>] [--nand <dir>] [--title <name>] [--skip <name>] [--only <name>] [--part <name>] [--jobs <n>] [--keep-build] [--no-build]" >&2; exit 2 ;;
    esac
done

die() { echo "setup: $*" >&2; exit 1; }

# Phase names are part of the progress protocol. The adjacent log messages are for people.
phase() {
    [[ -z ${RPX_PROGRESS-} ]] || echo "rpx-progress: phase $1"
}

if ((${#parts[@]} && (${#skipped[@]} || ${#selected_titles[@]} || !build))); then
    die "--part cannot be combined with --skip, --title, --only or --no-build"
fi

skips() {
    local name
    if ((${#parts[@]})); then
        for name in "${parts[@]}"; do [[ $name != "$1" ]] || return 1; done
        return 0
    fi
    for name in "${skipped[@]}"; do [[ $name != "$1" ]] || return 0; done
    return 1
}

for name in "${selected_titles[@]}"; do
    ! skips "$name" || die "$name is both asked for and skipped"
done

# Peak compile RSS measured at ~624 MiB for host C++, more than for generated code; budget 1 GiB/job.
default_jobs() {
    local cpus mem_kib mem_jobs
    cpus=$(nproc)
    mem_kib=$(awk '/^MemAvailable:/ { print $2; found=1; exit }
                   /^MemTotal:/ { total=$2 }
                   END { if (!found && total) print total }' /proc/meminfo 2>/dev/null || true)
    if [[ $mem_kib =~ ^[0-9]+$ ]] && ((mem_kib > 0)); then
        mem_jobs=$((mem_kib / 1048576))
        ((mem_jobs < 1)) && mem_jobs=1
        ((mem_jobs < cpus)) && cpus=$mem_jobs
    fi
    echo "$cpus"
}

if [[ -z $jobs ]]; then
    jobs=$(default_jobs)
elif [[ ! $jobs =~ ^[1-9][0-9]*$ ]]; then
    die "invalid job count: $jobs"
fi
export JOBS=$jobs

if [[ -z $dumps ]]; then
    if ((pull)) || [[ -n $otp || -d $local_dumps/console/storage_mlc01 || -f $nand/nand.json ]]; then
        dumps=$local_dumps/console
    else
        die "no local dumps found in $local_dumps/console (pass --dumps <dir>, or --pull to read from a live console)"
    fi
fi

((!only)) || [[ -f $nand/nand.json ]] || die "--only needs an initialized NAND"
((!tickets)) || [[ -f $nand/nand.json ]] || die "--tickets needs an initialized NAND"
if ((tickets && (only || ${#parts[@]} || ${#selected_titles[@]}))) || { ((tickets)) && [[ -n $otp ]]; }; then
    die "--tickets cannot be combined with --otp, --title, --only or --part"
fi

checksums() {
    (cd "$dumps" && find . -type f -not -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum >SHA256SUMS)
}

if ((pull)); then
    # console path:local path below $dumps.
    # /vol/system_slc/rights holds ES tickets (required by MCP to launch titles) and
    # sys/cert.sys (needed by titles whose TMD omits its certificate chain, such as Mii Maker).
    pulls=(
        /vol/storage_mlc01/sys/title/00050010:storage_mlc01/sys/title/00050010
        /vol/storage_mlc01/sys/title/00050030:storage_mlc01/sys/title/00050030
        /vol/storage_mlc01/sys/title/0005001b:storage_mlc01/sys/title/0005001b
        /vol/system/title/00050010/1000400a:system/title/00050010/1000400a
        /vol/system/config:system/config
        /vol/system/proc/prefs:system/proc/prefs
        /vol/system_slc/rights:system/rights
    )
    ((!tickets)) || pulls=("${pulls[-1]}")
    for item in "${pulls[@]}"; do
        phase "pull ${item%%:*}"
        echo "== pull ${item%%:*}"
        "${cli[@]}" sd pull "${item%%:*}" "$dumps/${item#*:}"
    done
    checksums
fi

[[ -n $otp || -d $dumps/storage_mlc01/sys/title || -f $nand/nand.json ]] || die "$dumps/storage_mlc01/sys/title not found"

if ((packaged)); then
    rpxrecomp=$repo/bin/rpxrecomp
elif [[ -n ${RPX_SETUP_TOOL-} ]]; then
    rpxrecomp=$RPX_SETUP_TOOL
else
    phase "rpxrecomp"
    echo "== rpxrecomp (jobs: $jobs)"
    target_dir=${CARGO_TARGET_DIR:-$repo/target}
    cargo build --release -j "$jobs" --manifest-path "$repo/Cargo.toml" --target-dir "$target_dir"
    rpxrecomp=$target_dir/release/rpxrecomp
fi

if ((tickets)); then
    phase "tickets"
    echo "== nand: adding tickets to $nand"
    exec "$rpxrecomp" nand tickets "$dumps" "$nand"
fi

if [[ -n $otp ]]; then
    phase "download"
    echo "== download system titles to $dumps"
    status=0
    "$rpxrecomp" nus system --otp "$otp" --to "$dumps" --fw "$fw_body" "${region_option[@]}" || status=$?
    # A failed download can have replaced some titles.
    [[ ! -f $dumps/SHA256SUMS ]] || checksums
    ((!status)) || exit "$status"
fi

if ((only)); then
    :
elif [[ -f $nand/nand.json ]]; then
    phase "nand"
    echo "== nand: checking $nand"
    "$rpxrecomp" nand upgrade --from "$dumps" "$nand"
    # Backfill sys/cert.sys if an older NAND lacks it or ES created it empty (needed for Mii Maker).
    if [[ -s $dumps/system/rights/sys/cert.sys && ! -s $nand/slc/rights/sys/cert.sys ]]; then
        mkdir -p "$nand/slc/rights/sys"
        cp "$dumps/system/rights/sys/cert.sys" "$nand/slc/rights/sys/cert.sys"
        echo "== nand: seeded slc/rights/sys/cert.sys from $dumps"
    fi
else
    phase "nand"
    echo "== nand init ($nand)"
    "$rpxrecomp" nand init --from "$dumps" "$nand"
    [[ -f $nand/nand.json ]] || die "nand init made no NAND in $nand"
fi

((build)) || exit 0
((only)) || skips iosu || [[ -f $fw_body ]] || die "$fw_body: decrypted fw.img body not found (set --fw or FW_BODY, or use --no-build)"

titles=$dumps/storage_mlc01/sys/title
installed=$nand/mlc/sys/title
os_code=title/00050010/1000400a/code

# A title can have metadata but no program. The dev shell's Bash has no compgen.
has_program() {
    local program
    for program in "$1"/code/*.[rR][pP][xX]; do [[ ! -f $program ]] || return 0; done
    return 1
}

# Set app to the directory to use for both program selection and compilation.
available() {
    for app in "$titles/$1" "$installed/$1"; do
        if has_program "$app"; then return 0; fi
    done
    return 1
}

missing_program() {
    local dir program
    for dir in "$installed/$1" "$titles/$1"; do
        if [[ -f $dir/code/cos.xml ]] && program=$("$rpxrecomp" program "$dir" 2>/dev/null) && [[ -n $program ]]; then
            echo "$program"
            return
        fi
    done
    echo "$installed/$1/code/*.rpx"
}

# Close Software returns to the NAND's Menu, even with a different coldboot title.
system=$nand/slc/config/system.xml
menu_pattern='<default_title_id[^>]*>[[:space:]]*00050010(10040[[:xdigit:]]00)[[:space:]]*</default_title_id>'
bundles=()
region=

# Without a Menu to give the region, prefer the first program in the dump, then the NAND.
regional() {
    local base found
    [[ $title == *\?* ]] || return 0
    if [[ -n $region ]]; then
        title=${title/\?/$region}
        return
    fi
    for base in "$titles" "$installed"; do
        for found in "$base/${title%%\?*}"[[:xdigit:]]"${title##*\?}"; do
            has_program "$found" || continue
            title=${found#"$base/"}
            return
        done
    done
}
while IFS=: read -r name title options _; do
    [[ -z $name || $name == \#* ]] && continue
    if [[ $name == menu && -f $system && $(<"$system") =~ $menu_pattern ]]; then
        menu=${BASH_REMATCH[1],,}
        title=00050010/$menu
        ((only)) || skips menu || available "$title" || die "configured Menu $menu is missing: $(missing_program "$title")"
    else
        regional
    fi
    if [[ $name == menu ]]; then
        if [[ $title == *\?* ]]; then
            echo "setup: no regional Wii U Menu found in the dump or console storage; Close Software may be unavailable" >&2
        else
            region=${title: -3:1}
        fi
    fi
    bundles+=("$name:$title:$options")
done <"$repo/scripts/system-titles.txt"

want_title() {
    local target=$1 t
    ! skips "$target" || return 1
    ((only)) || [[ $target != menu ]] || return 0
    ((${#selected_titles[@]} == 0)) && return 0
    for t in "${selected_titles[@]}"; do
        [[ $t == "$target" ]] && return 0
    done
    return 1
}

# An app asked for by name is not left out.
require_app() {
    local bundle name title
    for bundle in "${bundles[@]}"; do
        IFS=: read -r name title _ <<<"$bundle"
        [[ $name == "$1" ]] || continue
        available "$title" || die "unavailable $2: $name (missing $(missing_program "$title") in console storage and no program in the dump)"
        return
    done
    die "unknown or unavailable $2: $1"
}
for name in "${parts[@]}"; do
    [[ $name == iosu || $name == root ]] || require_app "$name" part
done
for name in "${selected_titles[@]}"; do
    require_app "$name" title
done

# With RPX_PROGRESS set (by Cafe), each stage announces itself and how many there are: the runtime unless
# RPX_SKIP_HOST is set, IOSU, root and the bundles.
stages=0
if ((!only)); then
    if [[ -z ${RPX_SKIP_HOST-} ]]; then stages=1; fi
    for part in iosu root; do skips "$part" || stages=$((stages + 1)); done
fi
for bundle in "${bundles[@]}"; do
    IFS=: read -r name title _ <<<"$bundle"
    if want_title "$name" && available "$title"; then stages=$((stages + 1)); fi
done
if ((only)); then
    ((stages == ${#selected_titles[@]})) || die "unknown, repeated or unavailable title: ${selected_titles[*]}"
    export RPX_SKIP_HOST=1
fi
stage=0
announce() {
    [[ -n ${RPX_PROGRESS-} ]] || return 0
    stage=$((stage + 1))
    echo "rpx-progress: stage $stage $stages $1"
}

# What the runtime asks of a build: the library, for this runtime (the build ID that recomp.mk and iosu.mk
# give it), and the record of the original files, with this one among them and all unchanged. An earlier
# build that still fits is as good as a new one.
suffix=so
[[ ${RPX_TARGET-} != *windows* ]] || suffix=dll
build_id() { (cd "$repo/runtime" && sha256sum "$@") | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1; }
usable() {
    local library=$1.$suffix sources=$1.sources program=$2 id=$3 table entry count
    [[ -f $library && -f $sources ]] || return 1
    LC_ALL=C grep -qaF -- "$id" "$library" || return 1
    # An ELF file that was cut short lacks the end of its section table.
    if [[ $(head -c 4 "$library" | od -An -c | tr -d ' ') == 177ELF ]]; then
        read -r table < <(od -An -t u8 -j 40 -N 8 "$library")
        read -r entry count < <(od -An -t u2 -j 58 -N 4 "$library")
        (($(wc -c <"$library") >= table + entry * count)) || return 1
    fi
    LC_ALL=C grep -qxF -- "$(realpath -- "$program")" < <(LC_ALL=C cut -b 67- "$sources") || return 1
    sha256sum --check --status -- "$sources"
}
unusable() { die "the build of $1 ended, but left no usable program in $2"; }

out=$(realpath -m "$out")
export HOST=$out/host
((!packaged)) || HOST=$repo/bin
# As host.mk names it.
cafe=$HOST/cafe
[[ $suffix != dll ]] || cafe+=.exe

if ((!only)); then
    if [[ -z ${RPX_SKIP_HOST-} ]]; then
        announce host
        echo "== host ($cafe)"
        make -f "$repo/runtime/host.mk" HOST="$HOST" JOBS="$jobs" -j"$jobs"
        [[ -s $cafe ]] || unusable host "$HOST"
    fi

    if ! skips iosu; then
        announce iosu
        echo "== iosu"
        "$rpxrecomp" iosu "$fw_body" -o "$out/iosu" "${keep_flag[@]}"
        usable "$out/iosu/iosu" "$fw_body" "$(build_id iosu_abi.h arm.h)" || unusable iosu "$out/iosu"
    fi

    if ! skips root; then
        announce root
        echo "== root"
        root=$dumps/system/$os_code/root.rpx
        # The NAND keeps it when the dump is gone.
        [[ -f $root ]] || root=$nand/slc/$os_code/root.rpx
        "$rpxrecomp" "$root" -o "$out/root" --coreinit all "${keep_flag[@]}"
        usable "$out/root/app" "$root" "$(build_id recomp_abi.h ppc.h)" || unusable root "$out/root"
    fi
fi

for bundle in "${bundles[@]}"; do
    IFS=: read -r name title options <<<"$bundle"
    want_title "$name" || continue
    if ! available "$title"; then
        echo "== $name (skipped: no program in $titles/$title/code or $installed/$title/code)"
        continue
    fi
    announce "$name"
    echo "== $name"
    program=$("$rpxrecomp" program "$app")
    # A dumped program can lack its OS libraries. Follow title::system_libraries_of's
    # search order, then try the installed set. Keep the libraries together.
    libs=()
    if [[ $app == "$titles/$title" ]]; then
        for volume in "$dumps/storage_mlc01/sys" "$dumps/system" "$dumps/slc" "$nand/slc"; do
            code=$volume/$os_code
            if [[ -f $code/coreinit.rpl && -f $code/gx2.rpl && -f $code/tcl.rpl ]]; then
                libs=(--system-libs "$code")
                break
            fi
        done
    fi
    # shellcheck disable=SC2086
    "$rpxrecomp" "$app" -o "$out/bundles/$name" --nand --coreinit all "${libs[@]}" "${keep_flag[@]}" $options
    # The library is named after the title's program.
    file=${program##*/}
    usable "$out/bundles/$name/${file%.*}" "$program" "$(build_id recomp_abi.h ppc.h)" || unusable "$name" "$out/bundles/$name"
done

echo
echo "Built in $out ($(du -sh "$out" | cut -f1)); NAND at $nand."
if ((packaged)); then
    cafe=${APPIMAGE:-$cafe}
elif [[ -n ${RPX_SETUP_TOOL-} && ! -x $cafe ]]; then
    cafe="$RPX_SETUP_TOOL run"
fi
if [[ $nand == "$data/nand" ]]; then
    echo "Run: $cafe"
else
    echo "Run: RECOMP_NAND=$nand $cafe"
fi
