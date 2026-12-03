#!/usr/bin/env bash
# run_suite.sh — the experiment registry: what we have run, and what a change
# invalidates.
#
# This answers the question that actually costs time: "the send path got faster, which captures
# are now worthless?"
#
#   ./run_suite.sh list                     every experiment, duration, claim
#   ./run_suite.sh show guard               one entry, with the exact command
#   ./run_suite.sh affected send-path-cost  what a change to that invalidates
#   ./run_suite.sh deps                     the closed dependency vocabulary
#   ./run_suite.sh validate                 check the registry before spending a night
#   ./run_suite.sh plan oss-guard           total time, no execution
#   ./run_suite.sh run  oss-guard oss-pair  chain them, sudo primed once
#
# The registry is experiments.tsv and is the ONLY thing to edit. This script
# composes each command from the row: tag ranges expand, STAGE_MIN comes from
# the row's stage_min, and the row's env is the only environment that reaches
# the runner. A row cannot disagree with what actually runs.
set -u

HERE=$(cd "$(dirname "$0")" && pwd); cd "$HERE" || exit 1
REG="$HERE/experiments.tsv"
LOG="thesis/recordings/suite_$(date +%F).log"
# USER CODE BEGIN Tunables
STAGE_OVERHEAD=2        # min per stage for build, flash and settle
# USER CODE END Tunables
#
# Everything below is machinery. The experiments themselves live in
# experiments.tsv, inside its own USER CODE block; edit a row there, not a
# function here.

[ -f "$REG" ] || { echo "!! $REG not found" >&2; exit 1; }

log() { printf '%s %s\n' "$(date '+%F %T')" "$*" | tee -a "$LOG"; }
rows() { grep -v '^#' "$REG" | grep -v '^[[:space:]]*$'; }
field() { rows | awk -F'\t' -v id="$1" -v n="$2" '$1==id {print $n; exit}'; }
hms() { printf '%dh%02dm' $(( $1 / 60 )) $(( $1 % 60 )); }

# expand_tags(): "e150-e159" -> "e150 e151 ... e159"; "e140,e141" -> "e140 e141";
# "e120" -> "e120". The range form is what makes a row self-describing: the tag
# count IS the stage count, so nothing has to state both.
expand_tags() {
  local spec=$1 out="" part lo hi p i
  for part in ${spec//,/ }; do
    if [[ $part =~ ^([a-z]+)([0-9]+)-[a-z]*([0-9]+)$ ]]; then
      p=${BASH_REMATCH[1]}; lo=${BASH_REMATCH[2]}; hi=${BASH_REMATCH[3]}
      # 10#: the t-series tags are zero-padded (t005), and bash would read
      # 005 as octal; the padding width of the low end is kept in the output
      for (( i=10#$lo; i<=10#$hi; i++ )); do out+=$(printf '%s%0*d ' "$p" "${#lo}" "$i"); done
    else
      out+="$part "
    fi
  done
  echo "${out% }"
}

# compose(): the row -> the exact shell command. One place, so `show`, `plan`
# and `run` can never describe something different from what executes.
compose() {
  local id=$1 tags stage_min script env cmd=""
  tags=$(expand_tags "$(field "$id" 2)")
  stage_min=$(field "$id" 4)
  script=$(field "$id" 6)
  env=$(field "$id" 7)
  [ "$stage_min" != 0 ] && cmd+="TAGS=\"$tags\" STAGE_MIN=$stage_min "
  [ "$env" != "-" ] && cmd+="$env "
  echo "$cmd$script"
}

cmd_list() {
  printf '  %-14s %-11s %7s  %s\n' ID TAGS TIME CLAIM
  rows | while IFS=$'\t' read -r id tags min stage_min deps script env claim; do
    printf '  %-14s %-11s %7s  %s\n' "$id" "$tags" "$(hms "$min")" "${claim:0:86}"
  done
  echo
  printf '  %s experiments, %s if every one were re-run\n' \
    "$(rows | wc -l)" "$(hms "$(rows | awk -F'\t' '{s+=$3} END{print s}')")"
}

cmd_show() {
  local id=$1
  [ -n "$(field "$id" 1)" ] || { echo "  no experiment '$id' — try: ./run_suite.sh list" >&2; return 1; }
  printf '\n  id        %s\n  tags      %s\n  expands   %s\n  duration  %s min\n' \
    "$id" "$(field "$id" 2)" "$(expand_tags "$(field "$id" 2)")" "$(field "$id" 3)"
  printf '  depends   %s\n\n  command   %s\n\n  %s\n\n' \
    "$(field "$id" 5)" "$(compose "$id")" "$(field "$id" 8)"
}

# cmd_affected(): the reason this file exists. Anchored commas on both sides, so
# "sync-depth" cannot match "sync-ladder".
cmd_affected() {
  local what=$1 n=0 t=0
  printf '\n  changing %s invalidates:\n' "'$what'"
  while IFS=$'\t' read -r id tags min stage_min deps script env claim; do
    case ",$deps," in *",$what,"*)
      printf '    %-14s %-11s %7s  %s\n' "$id" "$tags" "$(hms "$min")" "${claim:0:66}"
      n=$((n+1)); t=$((t+min)) ;;
    esac
  done < <(rows)
  if [ "$n" = 0 ]; then
    echo "    nothing. Either it is genuinely independent, or the dependency is"
    echo "    misspelt — check './run_suite.sh deps'."
  else
    printf '\n    %s experiments, %s of fleet time\n' "$n" "$(hms "$t")"
  fi
  echo
}

cmd_deps() {
  echo
  echo "  dependency vocabulary (closed set; extend experiments.tsv deliberately):"
  awk '/USER CODE BEGIN Dependencies/,/USER CODE END Dependencies/' "$REG" \
    | grep -oP '^#   \K[a-z-]+(?=  )' | sort -u | sed 's/^/    /'
  echo
  echo "  in use, with the count of experiments each invalidates:"
  rows | awk -F'\t' '{n=split($5,a,","); for(i=1;i<=n;i++) c[a[i]]++}
       END{for(k in c) printf "    %-18s %d\n", k, c[k]}' | sort
  echo
}

# cmd_validate(): everything that has cost a run at some point. Cheap to run,
# and the alternative is discovering it at 02:00.
cmd_validate() {
  local bad=0 vocab seen_tags="" id tags min stage_min deps script env claim d tg
  vocab=$(awk '/USER CODE BEGIN Dependencies/,/USER CODE END Dependencies/' "$REG" \
          | grep -oP '^#   \K[a-z-]+(?=  )')
  echo
  while IFS=$'\t' read -r id tags min stage_min deps script env claim; do
    # every dependency spelt as the vocabulary spells it
    for d in ${deps//,/ }; do
      grep -qx -- "$d" <<<"$vocab" || { echo "  !! $id: '$d' is not in the vocabulary"; bad=1; }
    done
    # the script exists and can run
    [ -x "${script%% *}" ] || { echo "  !! $id: ${script%% *} missing or not executable"; bad=1; }
    # build-time knobs against a script that cannot build. run_ramp.sh only
    # captures, so BERPS_* and BUILD_CONFIG reach nothing and the fleet keeps
    # whatever it was last flashed with. Cost two hours on 2026-08-07: the
    # environment was right, the capture complete, and the firmware wrong.
    case "$env" in *BERPS_*|*BUILD_CONFIG*)
      grep -qE 'build\.sh|run_single|run_test|run_.*_t\.sh|sweep|pair|holdover|chaos' <<<"$script" || {
        echo "  !! $id: env sets build knobs but '${script%% *}' never builds."
        echo "        Use ./run_single.sh, which builds, flashes and verifies the tag."
        bad=1; } ;;
    esac
    # every BERPS_* knob must be on build.sh's forwarding whitelist, or it is
    # silently dropped and the firmware builds with the compiled-in default
    # while the recording claims the override. Nearly cost the night of
    # 2026-08-10: BERPS_PERIOD_TAIL was written into a row before the
    # whitelist knew it.
    if [ "$env" != "-" ]; then
      local kn tok var
      kn=$(grep -oP '^KNOBS="\K[^"]+' build.sh | tr '\n' ' ')
      for tok in $env; do
        case "$tok" in BERPS_*=*)
          var=${tok%%=*}
          case " $kn BERPS_BUILD_TAG " in *" $var "*) ;; *)
            echo "  !! $id: $var is not on build.sh's KNOBS whitelist — the -D would be silently dropped"
            bad=1 ;;
          esac ;;
        esac
      done
    fi
    # no tag appears in two experiments
    for tg in $(expand_tags "$tags"); do
      case " $seen_tags " in *" $tg "*)
        echo "  !! $id: tag $tg already claimed by another experiment"; bad=1 ;;
      esac
      seen_tags+="$tg "
    done
    # for sweeps, the stated total must match stages x stage_min
    if [ "$stage_min" != 0 ]; then
      local n exp; n=$(wc -w <<<"$(expand_tags "$tags")")
      exp=$(( n * (stage_min + STAGE_OVERHEAD) ))
      [ "$min" -ge "$((exp - n))" ] && [ "$min" -le "$((exp + n))" ] || {
        echo "  !! $id: min=$min but $n stages x ${stage_min}min is about ${exp}min"; bad=1; }
    fi
  done < <(rows)
  [ "$bad" = 0 ] && echo "  registry valid: $(rows | wc -l) experiments, no tag collisions"
  echo
  return $bad
}

cmd_plan() {
  local t=0 id min
  echo
  for id in "$@"; do
    min=$(field "$id" 3)
    [ -n "$min" ] || { echo "  !! unknown experiment '$id'" >&2; return 1; }
    printf '  %-14s %7s  %s\n' "$id" "$(hms "$min")" "$(compose "$id")"
    t=$((t + min))
  done
  printf '\n  total %s, finishing about %s\n\n' \
    "$(hms $t)" "$(date -d "+$t minutes" '+%a %H:%M')"
}

# cmd_run(): chain the named experiments. sudo is primed HERE and held, never by
# the individual runners: a stage that primes its own sits at a password prompt
# hours later with nobody awake (cost the night of 2026-08-01).
cmd_run() {
  local id rc=0 cmd
  cmd_validate || { echo "  refusing to run an invalid registry" >&2; return 1; }
  cmd_plan "$@" || return 1
  if pgrep -f "run_ram[p]\.sh|run_.*swee[p]\.sh|run_.*chao[s]\.sh|run_holdove[r]|sigrok-cl[i]" >/dev/null; then
    log "ABORT: a capture is already running — refusing to compete for the fleet"; return 1
  fi
  # NO_SUDO=1 skips the prime and keepalive entirely, for chains whose every
  # row runs sudo-free (NO_SIGROK rows: sigrok is the chain's only sudo user).
  # Without this, a remotely-instructed launch with nobody at the keyboard
  # dies right here at the password prompt.
  if [ "${NO_SUDO:-0}" = 1 ]; then
    log "NO_SUDO=1: skipping sudo prime — every row must be sudo-free (NO_SIGROK)"
  else
    log "priming sudo once for the whole chain"
    sudo -n true 2>/dev/null || sudo -v || { log "ABORT: sudo failed"; return 1; }
    # Global, not local: the EXIT trap runs after this function's scope is gone,
    # and under set -u a local would trip "unbound variable" there.
    ( while true; do sudo -n true 2>/dev/null; sleep 60; done ) & KEEPALIVE=$!
    trap 'kill "${KEEPALIVE:-}" 2>/dev/null' EXIT INT TERM
  fi

  for id in "$@"; do
    cmd=$(compose "$id")
    log "=== START $id: $cmd ==="
    # env -i, then only what the row asks for. Inheriting the invoking shell
    # would defeat the point of putting the environment in the registry: on
    # 2026-08-05 a STAGE_MIN=30 meant for oss-depth leaked into oss-guard and
    # ran its stages at a quarter of their intended length.
    if env -i HOME="$HOME" PATH="$PATH" USER="${USER:-}" TERM="${TERM:-dumb}" \
         bash -c "cd '$HERE' && $cmd" >> "$LOG" 2>&1; then
      log "=== OK $id ==="
    else
      rc=1
      log "=== FAILED $id ==="
      [ -n "${KEEP_GOING:-}" ] || { log "stopping the chain (set KEEP_GOING=1 to continue)"; break; }
    fi
  done
  log "=== suite finished (rc=$rc) ==="
  return $rc
}

case "${1:-list}" in
  list)     cmd_list ;;
  show)     shift; cmd_show "${1:?usage: show <id>}" ;;
  affected) shift; cmd_affected "${1:?usage: affected <dependency>}" ;;
  deps)     cmd_deps ;;
  validate) cmd_validate ;;
  plan)     shift; [ $# -gt 0 ] || { echo "usage: plan <id>..." >&2; exit 1; }; cmd_plan "$@" ;;
  run)      shift; [ $# -gt 0 ] || { echo "usage: run <id>..." >&2; exit 1; }; cmd_run "$@" ;;
  *)        sed -n '2,20p' "$0" | sed 's/^# \?//' ;;
esac
