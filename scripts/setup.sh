#!/usr/bin/env bash
# setup.sh [options]
#
# Builds the recompiler, host runtime, IOSU processes, root, and system title bundles from local
# console dumps (default: build/dumps/console) into build/recomp, and
# initializes the virtual NAND if it does not exist yet.
#
# Options:
#   --pull               Pull fresh system files from a live console via cafe-debug first
#   --console <address>  Console address for --pull (passed to cafe-debug)
#   --dumps <dir>        Dumps directory containing storage_mlc01/ and system/
#   --fw <file>          Decrypted fw.img body for IOSU (default: build/dumps/fw/fw-body.bin)
#   --out <dir>          Output tree (default: build/recomp)
#   --nand <dir>         Virtual NAND path (default: $RECOMP_NAND or ~/.local/share/rpxrecomp/nand)
#   --title <name>       Build the named bundle(s) and the Menu; may be repeated
#   --only <name>        Rebuild just this bundle on an existing setup, retaining intermediates
#   --keep-build         Keep intermediate generated C/object files in each bundle
#   --no-build           Stop after pulling/initializing the NAND
#   --jobs <n>           Parallel build jobs (default: $JOBS or capped by available RAM)
#
# Environment: CAFE_DEBUG (default: cafe-debug), RECOMP_NAND, FW_BODY, JOBS. RPX_SKIP_HOST=1 keeps the
# host runtime that is there, as Cafe does while it is open.
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
if [[ -z ${RECOMP_IN_SHELL-} ]]; then
    exec "$repo/scripts/shell.sh" "$0" "$@"
fi

pull=0
cli=("${CAFE_DEBUG:-cafe-debug}")
dumps=
fw_body=${FW_BODY:-$repo/build/dumps/fw/fw-body.bin}
out=$repo/build/recomp
nand=${RECOMP_NAND:-${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand}
build=1
keep_flag=()
jobs=${JOBS:-}
only=0
selected_titles=()

while (($#)); do
    case $1 in
        --pull) pull=1; shift ;;
        --console) cli+=(--console "$2"); shift 2 ;;
        --dumps) dumps=$2; shift 2 ;;
        --fw) fw_body=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --nand) nand=$2; shift 2 ;;
        --only) only=1; keep_flag=(--keep-build); selected_titles+=("$2"); shift 2 ;;
        --title) selected_titles+=("$2"); shift 2 ;;
        --jobs) jobs=$2; shift 2 ;;
        --keep-build) keep_flag=(--keep-build); shift ;;
        --no-build) build=0; shift ;;
        -h|--help)
            sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'
            exit 0
            ;;
        *) echo "usage: setup.sh [--pull [--console <addr>]] [--dumps <dir>] [--fw <file>] [--out <dir>] [--nand <dir>] [--title <name>] [--only <name>] [--jobs <n>] [--keep-build] [--no-build]" >&2; exit 2 ;;
    esac
done

die() { echo "setup: $*" >&2; exit 1; }

# Peak compile RSS measured at ~576 MiB for generated C and ~624 MiB for host C++; budget 1 GiB/job.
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
    if ((pull)) || [[ -d $repo/build/dumps/console/storage_mlc01 ]]; then
        dumps=$repo/build/dumps/console
    else
        die "no local dumps found in build/dumps/console (pass --dumps <dir>, or --pull to read from a live console)"
    fi
fi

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
    for item in "${pulls[@]}"; do
        echo "== pull ${item%%:*}"
        "${cli[@]}" sd pull "${item%%:*}" "$dumps/${item#*:}"
    done
    (cd "$dumps" && find . -type f -not -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum >SHA256SUMS)
fi

[[ -d $dumps/storage_mlc01/sys/title ]] || die "$dumps/storage_mlc01/sys/title not found"

echo "== rpxrecomp (jobs: $jobs)"
target_dir=${CARGO_TARGET_DIR:-$repo/target}
cargo build --release -j "$jobs" --manifest-path "$repo/Cargo.toml" --target-dir "$target_dir"
rpxrecomp=$target_dir/release/rpxrecomp

if ((only)); then
    [[ -f $nand/nand.json ]] || die "--only needs an initialized NAND"
elif [[ -f $nand/nand.json ]]; then
    echo "== nand: checking $nand"
    "$rpxrecomp" nand upgrade --from "$dumps" "$nand"
    # Backfill sys/cert.sys if an older NAND lacks it or ES created it empty (needed for Mii Maker).
    if [[ -s $dumps/system/rights/sys/cert.sys && ! -s $nand/slc/rights/sys/cert.sys ]]; then
        mkdir -p "$nand/slc/rights/sys"
        cp "$dumps/system/rights/sys/cert.sys" "$nand/slc/rights/sys/cert.sys"
        echo "== nand: seeded slc/rights/sys/cert.sys from $dumps"
    fi
else
    echo "== nand init ($nand)"
    "$rpxrecomp" nand init --from "$dumps" "$nand"
fi

((build)) || exit 0
((only)) || [[ -f $fw_body ]] || die "$fw_body: decrypted fw.img body not found (set --fw or FW_BODY, or use --no-build)"

titles=$dumps/storage_mlc01/sys/title
# Close Software returns to the NAND's Menu, even with a different coldboot title.
system=$nand/slc/config/system.xml
menu_pattern='<default_title_id[^>]*>[[:space:]]*00050010(10040[[:xdigit:]]00)[[:space:]]*</default_title_id>'
bundles=()
if [[ -f $system && $(<"$system") =~ $menu_pattern ]]; then
    menu=${BASH_REMATCH[1],,}
    ((only)) || [[ -d $titles/00050010/$menu/code ]] || die "configured Menu $menu is missing from $titles/00050010"
    bundles+=("menu:00050010/$menu:")
else
    for menu in "$titles"/00050010/10040[[:xdigit:]]00; do
        [[ -d $menu/code ]] || continue
        bundles+=("menu:00050010/${menu##*/}:")
        break
    done
    if ((${#bundles[@]} == 0)); then
        echo "setup: no regional Wii U Menu found in $titles/00050010; Close Software may be unavailable" >&2
    fi
fi

# name:title directory:extra rpxrecomp options. HOME Menu uses slot hbm; overlay applets share slot overlay.
bundles+=(
    "set:00050010/10047100:"
    "mii:00050010/1004a100:"
    "notif:00050010/1004d100:"
    "pcl:00050010/10048100:"
    "activitylog:00050010/1004c100:"
    "chat:00050010/1005a100:"
    "safe:00050010/1004e100:"
    "usersettings:00050010/10049100:"
    "frd:00050030/1001510a:--slot overlay"
    "miiverse:00050030/1001610a:--slot overlay"
    "hbm:00050030/1001010a:--slot hbm"
    "browser:00050030/1001210a:--slot overlay"
    "dlmgr:00050030/1001810a:--slot overlay"
)
# Some dumps have eShop metadata but no program.
if [[ -f $titles/00050030/1001410a/code/wave.rpx ]]; then
    bundles+=("eshop:00050030/1001410a:--slot overlay")
fi

want_title() {
    local target=$1 t
    ((only)) || [[ $target != menu ]] || return 0
    ((${#selected_titles[@]} == 0)) && return 0
    for t in "${selected_titles[@]}"; do
        [[ $t == "$target" ]] && return 0
    done
    return 1
}

# With RPX_PROGRESS set (by Cafe), each stage announces itself and how many there are: the runtime unless
# RPX_SKIP_HOST is set, IOSU, root and the bundles.
stages=3
if [[ -n ${RPX_SKIP_HOST-} ]]; then stages=2; fi
if ((only)); then stages=0; fi
for bundle in "${bundles[@]}"; do
    IFS=: read -r name title _ <<<"$bundle"
    if want_title "$name" && [[ -d $titles/$title/code ]]; then stages=$((stages + 1)); fi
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

out=$(realpath -m "$out")
export HOST=$out/host

if ((!only)); then
    if [[ -z ${RPX_SKIP_HOST-} ]]; then
        announce host
        echo "== host ($HOST/cafe)"
        make -f "$repo/runtime/host.mk" HOST="$HOST" JOBS="$jobs" -j"$jobs"
    fi

    announce iosu
    echo "== iosu"
    "$rpxrecomp" iosu "$fw_body" -o "$out/iosu" "${keep_flag[@]}"

    announce root
    echo "== root"
    "$rpxrecomp" "$dumps/system/title/00050010/1000400a/code/root.rpx" -o "$out/root" --coreinit all "${keep_flag[@]}"
fi

for bundle in "${bundles[@]}"; do
    IFS=: read -r name title options <<<"$bundle"
    want_title "$name" || continue
    if [[ ! -d $titles/$title/code ]]; then
        echo "== $name (skipped: $titles/$title/code not in dump)"
        continue
    fi
    announce "$name"
    echo "== $name"
    # shellcheck disable=SC2086
    "$rpxrecomp" "$titles/$title" -o "$out/bundles/$name" --nand --coreinit all --gx2 real "${keep_flag[@]}" $options
done

echo
echo "Built in $out ($(du -sh "$out" | cut -f1)); NAND at $nand."
default_nand=${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand
if [[ $nand == "$default_nand" ]]; then
    echo "Run: $out/host/cafe"
else
    echo "Run: RECOMP_NAND=$nand $out/host/cafe"
fi
