#!/bin/sh
# Self-healing watchdog for early-boot opendirectoryd SystemCache refresh wedges.
# Fixes two distinct failure modes on macOS 27.3 (jinghu):
#   1. UID 501 (unixnu) SystemCache refresh wedge -> 4.004s getpwuid(501) stalls.
#   2. System user (e.g. _trustd) early-boot refresh wedge -> dasd's com.apple.bg.system.task
#      serial queue blocks forever in getpwnam_r(), deadlocking cloudd -> accountsd -> akd ->
#      AppleIDSettings (Apple ID sign-in spins indefinitely!).
# Flushing SystemCache unblocks FUTURE lookups, while restarting any daemon already wedged
# on an orphaned pre-flush opendirectoryd Request ID lets launchd respawn it cleanly.
PATH=/usr/bin:/bin:/usr/sbin:/sbin
LOG=/var/log/jinghu-od-health.log

# Background system daemons safe to SIGTERM when wedged on an orphaned OD request (launchd respawns)
RESTART_WHITELIST="dasd cloudd accountsd secd akd bird apsd coreduetd duetexpertd nsurlsessiond"

is_whitelisted() {
    case " $RESTART_WHITELIST " in
        *" $1 "*) return 0 ;;
        *) return 1 ;;
    esac
}

# Find PIDs with an opendirectoryd request stuck >= 4.0s (4000000 us)
# Actual `odutil show requests` table format on macOS 27.3:
#   155 -- dasd -- total (1)
#            1381       5    getpwnam 53035051                     SystemCache
list_stuck_od_procs() {
    /usr/bin/odutil show requests 2>/dev/null | /usr/bin/awk '
        /^[0-9]+[[:space:]]+--[[:space:]]+[^[:space:]]+[[:space:]]+--/ {
            cur_pid = $1
            cur_name = $3
            next
        }
        /^[[:space:]]+[0-9]+[[:space:]]+[0-9]+[[:space:]]+[^[:space:]]+[[:space:]]+[0-9]+/ {
            if (cur_pid != "" && ($4 + 0) >= 4000000) {
                print cur_pid, cur_name
            }
        }
    ' | /usr/bin/sort -u
}

# Pre-warm a lookup in a bounded child process (2s timeout) so watchdog itself can never hang
probe_lookup_ms() {
    expr="$1"
    /usr/bin/perl -MTime::HiRes=time -e '
        my $t = time;
        my $pid = fork();
        exit 9999 unless defined $pid;
        if ($pid == 0) { eval $ARGV[0]; exit 0; }
        my $deadline = $t + 2.0;
        while (time < $deadline) {
            my $r = waitpid($pid, 1); # WNOHANG
            if ($r == $pid) {
                printf "%.0f\n", (time - $t) * 1000;
                exit 0;
            }
            select(undef, undef, undef, 0.02);
        }
        kill 9, $pid;
        waitpid($pid, 0);
        print "2000\n";
    ' "$expr" 2>/dev/null || echo 0
}

check_and_heal() {
    reason="$1"
    ms501=$(probe_lookup_ms 'getpwuid(501)')
    mstr=$(probe_lookup_ms 'getpwnam("_trustd")')
    stale=0
    lr=$(/usr/bin/odutil show cache 2>/dev/null | /usr/bin/awk '/"unixnu"/{f=1} f && /"Last Refresh"/{gsub(/[^0-9]/,"",$0); print; exit}' 2>/dev/null || echo 0)
    case "$lr" in
        ''|*[!0-9]*) lr=0 ;;
    esac
    if [ "$lr" -ge 3600 ]; then
        stale=1
    fi

    stuck_list=$(list_stuck_od_procs)
    has_stuck=0
    if [ -n "$stuck_list" ]; then
        has_stuck=1
    fi

    if [ "$ms501" -ge 250 ] || [ "$mstr" -ge 250 ] || [ "$stale" -eq 1 ] || [ "$has_stuck" -eq 1 ]; then
        /usr/bin/dscacheutil -flushcache >/dev/null 2>&1 || true
        sleep 1
        ms501_2=$(probe_lookup_ms 'getpwuid(501)')
        mstr_2=$(probe_lookup_ms 'getpwnam("_trustd")')

        # Re-check stuck OD requests AFTER cache flush; kick any whitelisted daemon still wedged
        # on an orphaned pre-flush Request ID so launchd respawns it onto the fresh cache.
        kicked=""
        still_stuck=$(list_stuck_od_procs)
        if [ -n "$still_stuck" ]; then
            OLDIFS="$IFS"
            IFS='
'
            for entry in $still_stuck; do
                pid=$(printf '%s\n' "$entry" | /usr/bin/awk '{print $1}')
                name=$(printf '%s\n' "$entry" | /usr/bin/awk '{print $2}')
                case "$pid" in
                    ''|*[!0-9]*) continue ;;
                esac
                if [ -n "$name" ] && is_whitelisted "$name"; then
                    /bin/kill -TERM "$pid" >/dev/null 2>&1 || true
                    kicked="${kicked}${name}(${pid}) "
                fi
            done
            IFS="$OLDIFS"
        fi
        printf '[%s] %s: healed OD (u501=%sms->%sms _trustd=%sms->%sms lr=%ss stuck=%s kicked=[%s])\n' \
            "$(date '+%F %T')" "$reason" "$ms501" "$ms501_2" "$mstr" "$mstr_2" "$lr" "$has_stuck" "$kicked" >> "$LOG"
    fi
}

# Early-boot checks catch both UID 501 and _trustd/dasd startup races immediately.
sleep 6
check_and_heal boot+6s
sleep 8
check_and_heal boot+14s
sleep 12
check_and_heal boot+26s

# Periodic low-overhead health check every 3 minutes (prevents 2-hour TTL refresh wedge).
while :; do
    sleep 180
    check_and_heal periodic
done
