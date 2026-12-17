#!/system/bin/sh
# uid_speed_ctl.sh - Phone-side root helper for uid_speed.ko (Stage 3+)
# Usage:
#   sh uid_speed_ctl.sh load [ko_path]
#   sh uid_speed_ctl.sh on <pkg_or_uid> <scale_or_0> [rt] [novct] [nosleep]
#   sh uid_speed_ctl.sh fg <scale_or_0> [rt] [novct] [nosleep]
#   sh uid_speed_ctl.sh scale <scale_or_0>
#   sh uid_speed_ctl.sh freeze
#   sh uid_speed_ctl.sh jump <signed_ms> [force]
#   sh uid_speed_ctl.sh sleep <0|1>
#   sh uid_speed_ctl.sh vct <0|1>
#   sh uid_speed_ctl.sh rt <0|1>
#   sh uid_speed_ctl.sh off
#   sh uid_speed_ctl.sh status
#   sh uid_speed_ctl.sh unload

PROC="/proc/uid_speed"
DEFAULT_KO="/data/1/uid_speed.ko"

parse_scale() {
  raw="$1"
  if [ "$raw" = "0" ] || [ "$raw" = "0.0" ]; then
    echo "0"
    return 0
  fi
  case "$raw" in
    *.*)
      awk -v v="$raw" 'BEGIN {
        m = int(v * 1000 + 0.5);
        if (m == 0) { print 0; exit 0; }
        if (m < 100 || m > 100000) exit 1;
        print m;
      }'
      ;;
    *)
      if [ "$raw" -ge 100 ] 2>/dev/null && [ "$raw" -le 100000 ] 2>/dev/null; then
        echo "$raw"
      elif [ "$raw" -ge 1 ] 2>/dev/null && [ "$raw" -le 100 ] 2>/dev/null; then
        echo $((raw * 1000))
      else
        return 1
      fi
      ;;
  esac
}

resolve_uid() {
  arg="$1"
  case "$arg" in
    ''|*[!0-9]*)
      line=$(cmd package list packages -U "$arg" 2>/dev/null | grep "package:$arg " | head -n 1)
      uid=$(echo "$line" | sed -n 's/.*uid:\([0-9][0-9]*\).*/\1/p')
      if [ -z "$uid" ]; then
        echo "Error: cannot resolve UID for package '$arg'" >&2
        return 1
      fi
      echo "$uid"
      ;;
    *)
      echo "$arg"
      ;;
  esac
}

detect_fg_pkg() {
  line=$(dumpsys activity activities 2>/dev/null | grep -E 'topResumedActivity|mResumedActivity' | head -n 1)
  pkg=$(echo "$line" | sed -n 's/.* \([A-Za-z0-9_][A-Za-z0-9_.]*\)\/[^ ]*.*/\1/p')
  if [ -z "$pkg" ]; then
    echo "Error: cannot detect foreground package" >&2
    return 1
  fi
  echo "$pkg"
}

apply_target() {
  uid="$1"
  milli="$2"
  shift 2
  rt_val=0
  vct_val=1
  sleep_val=1
  for opt in "$@"; do
    case "$opt" in
      rt|1) rt_val=1 ;;
      novct) vct_val=0 ;;
      nosleep) sleep_val=0 ;;
    esac
  done
  echo "uid $uid scale $milli realtime $rt_val vct $vct_val sleep $sleep_val" > "$PROC"
  cat "$PROC"
}

case "$1" in
  load)
    ko="${2:-$DEFAULT_KO}"
    if [ -e "$PROC" ]; then
      echo "uid_speed already loaded"
      exit 0
    fi
    insmod "$ko"
    cat "$PROC"
    ;;
  on)
    [ -e "$PROC" ] || { echo "Error: $PROC not found (run 'load' first)" >&2; exit 1; }
    [ $# -ge 3 ] || { echo "Usage: $0 on <pkg_or_uid> <scale_or_0> [rt] [novct] [nosleep]" >&2; exit 1; }
    uid=$(resolve_uid "$2") || exit 1
    milli=$(parse_scale "$3") || { echo "Error: invalid scale '$3'" >&2; exit 1; }
    shift 3
    apply_target "$uid" "$milli" "$@"
    ;;
  fg)
    [ -e "$PROC" ] || { echo "Error: $PROC not found (run 'load' first)" >&2; exit 1; }
    [ $# -ge 2 ] || { echo "Usage: $0 fg <scale_or_0> [rt] [novct] [nosleep]" >&2; exit 1; }
    pkg=$(detect_fg_pkg) || exit 1
    uid=$(resolve_uid "$pkg") || exit 1
    milli=$(parse_scale "$2") || { echo "Error: invalid scale '$2'" >&2; exit 1; }
    echo "foreground=$pkg uid=$uid"
    shift 2
    apply_target "$uid" "$milli" "$@"
    ;;
  scale)
    [ -e "$PROC" ] && [ $# -ge 2 ] || { echo "Usage: $0 scale <scale_or_0>" >&2; exit 1; }
    milli=$(parse_scale "$2") || { echo "Error: invalid scale '$2'" >&2; exit 1; }
    echo "scale $milli" > "$PROC"
    cat "$PROC"
    ;;
  freeze)
    [ -e "$PROC" ] || { echo "Error: $PROC not found" >&2; exit 1; }
    echo "scale 0" > "$PROC"
    cat "$PROC"
    ;;
  jump)
    [ -e "$PROC" ] && [ $# -ge 2 ] || { echo "Usage: $0 jump <signed_ms> [force]" >&2; exit 1; }
    if [ "$3" = "force" ]; then
      echo "jump $2 force" > "$PROC"
    else
      echo "jump $2" > "$PROC"
    fi
    cat "$PROC"
    ;;
  sleep)
    [ -e "$PROC" ] && [ $# -ge 2 ] || { echo "Usage: $0 sleep <0|1>" >&2; exit 1; }
    echo "sleep $2" > "$PROC"
    cat "$PROC"
    ;;
  vct)
    [ -e "$PROC" ] && [ $# -ge 2 ] || { echo "Usage: $0 vct <0|1>" >&2; exit 1; }
    echo "vct $2" > "$PROC"
    cat "$PROC"
    ;;
  rt)
    [ -e "$PROC" ] && [ $# -ge 2 ] || { echo "Usage: $0 rt <0|1>" >&2; exit 1; }
    echo "realtime $2" > "$PROC"
    cat "$PROC"
    ;;
  off)
    if [ -e "$PROC" ]; then
      if [ "$2" = "force" ]; then
        echo "off force" > "$PROC"
      else
        cur_uid=$(sed -n 's/^uid=\([0-9][0-9]*\)$/\1/p' "$PROC" | head -n 1)
        if [ -n "$cur_uid" ] && [ "$cur_uid" -gt 1000 ] 2>/dev/null && ps -A -o UID= 2>/dev/null | grep -qw "$cur_uid"; then
          echo "off" > "$PROC"
        else
          echo "off force" > "$PROC"
        fi
      fi
      cat "$PROC"
    else
      echo "uid_speed not loaded"
    fi
    ;;
  status)
    if [ -e "$PROC" ]; then
      cat "$PROC"
    else
      echo "uid_speed not loaded"
    fi
    ;;
  unload)
    if [ -e "$PROC" ]; then
      echo "off force" > "$PROC"
    fi
    rmmod uid_speed
    echo "uid_speed unloaded"
    ;;
  "")
    echo "=== uid_speed status ==="
    if [ -e "$PROC" ]; then
      cat "$PROC"
    else
      echo "uid_speed not loaded (/proc/uid_speed missing)"
    fi
    echo ""
    echo "Usage: sh $0 {load|fg <scale>|on <pkg|uid> <scale>|scale <scale>|freeze|jump <ms>|sleep <0|1>|vct <0|1>|rt <0|1>|off|status|unload}"
    echo "One-tap scripts (no args needed): /data/1/0*.sh"
    exit 0
    ;;
  *)
    echo "Usage: $0 {load [ko]|on <pkg|uid> <scale>|fg <scale>|scale <scale>|freeze|jump <ms> [force]|sleep <0|1>|vct <0|1>|rt <0|1>|off|status|unload}" >&2
    exit 1
    ;;
esac
