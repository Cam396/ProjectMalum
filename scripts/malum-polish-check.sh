#!/usr/bin/env bash
# malum-polish-check.sh: is the desktop free of crash loops and of alerts a normal Mac wouldn't show?
# Read-only, under two minutes. Run on the Pi as root, at least five minutes after boot.
# PASS/FAIL lines decide the exit status. KNOWN lines are faults Malum can't fix and don't count; INFO lines are
# evidence for faults whose cause isn't settled.
# nsattributedstringagent is INFO only: a stock MacBook Air logs the same icon cache fault.
#
#   sudo ./malum-polish-check.sh [--user SHORTNAME]
set -uo pipefail

LABELS="com.apple.peakpowermanagerd com.apple.iomfb_fdr_loader com.apple.lskdd"
SU=/Library/Preferences/com.apple.SoftwareUpdate
FAILS=0 KNOWNS=0
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILS=$((FAILS + 1)); }
known() { echo "KNOWN $*"; KNOWNS=$((KNOWNS + 1)); }
info() { echo "INFO  $*"; }

# bounded SECONDS COMMAND...: macOS has no timeout(1).
bounded() {
    local limit="$1" pid waited=0
    shift
    "$@" &
    pid=$!
    while kill -0 "$pid" 2>/dev/null; do
        if [ "$waited" -ge "$limit" ]; then
            kill "$pid" 2>/dev/null
            wait "$pid" 2>/dev/null
            echo "(stopped after ${limit}s; output is partial)"
            return 0
        fi
        sleep 1
        waited=$((waited + 1))
    done
    wait "$pid"
}

[ "$(id -u)" -eq 0 ] || { echo "run as root (sudo $0)" >&2; exit 2; }
CHECK_USER="$(stat -f %Su /dev/console)"
if [ "${1:-}" = "--user" ] && [ "$#" -ge 2 ]; then CHECK_USER="$2"; fi
HOME_DIR="$(dscl . -read "/Users/$CHECK_USER" NFSHomeDirectory | awk '{print $2}')"

boot="$(sysctl -n kern.boottime | sed 's/^{ sec = \([0-9]*\).*/\1/')"
up=$(($(date +%s) - boot))
info "up ${up}s, user $CHECK_USER, $(sw_vers -buildVersion), $(date)"
if [ "$up" -lt 300 ]; then info "up less than five minutes: some faults only come later, run this again"; fi

# 1. launchd jobs that can't work here
disabled="$(launchctl print-disabled system)"
listed="$(launchctl list)"
for label in $LABELS; do
    if ! grep -E -q "\"$label\" => (disabled|true)" <<< "$disabled"; then
        fail "$label is not disabled"
    elif awk -v l="$label" '$3 == l { found = 1 } END { exit !found }' <<< "$listed"; then
        fail "$label is disabled but still loaded (reboot needed?)"
    else
        pass "$label is disabled and not loaded"
    fi
done
# launchd's own idle and memory-pressure exits are SIGKILL and SIGTERM; a healthy Mac is full of them.
awk 'NR > 1 && $2 != 0 && $2 != "-" && $2 != -9 && $2 != -15 { print "INFO  last exit status " $2 (($1 == "-") ? ", not running" : ", running") ": " $3 }' <<< "$listed"

# 2. crash reports from this boot. Without an RTC battery the clock is behind until the network sets it, so file
# names and times can predate kern.boottime; the boot session UUID in each report can't be wrong.
session="$(sysctl -n kern.bootsessionuuid)"
files="$(grep -l -F "\"$session\"" {/Library,"$HOME_DIR/Library"}/Logs/DiagnosticReports/{,Retired/}*.ips 2>/dev/null)"
# count_reports NAME [OFFSET]: this boot's reports for NAME, or only those with a frame at that image offset.
count_reports() {
    local file count=0
    while IFS= read -r file; do
        case "${file##*/}" in "$1"-20[0-9][0-9]-*) ;; *) continue ;; esac
        if [ -z "${2:-}" ] || grep -E -q "\"imageOffset\" ?: ?$2[^0-9]" "$file"; then count=$((count + 1)); fi
    done <<< "$files"
    echo "$count"
}
# check_reports NAME OFFSET WHY: the crash at OFFSET (26B131's binary) is known, any other crash of NAME isn't.
check_reports() {
    local all same
    all="$(count_reports "$1")"
    same="$(count_reports "$1" "$2")"
    if [ "$same" -gt 0 ]; then known "$same $1 report(s) this boot: $3"; fi
    if [ "$all" -gt "$same" ]; then fail "$((all - same)) $1 report(s) this boot, not the known crash"; fi
    if [ "$all" -eq 0 ]; then pass "no $1 report this boot"; fi
}
# mobileactivationd crashes far more often than it leaves a report, so launchd's own counters decide.
check_activation() {
    local job runs crashes signal all same
    job="$(launchctl print system/com.apple.mobileactivationd 2>/dev/null)"
    runs="$(sed -n 's/^[[:space:]]*runs = //p' <<< "$job")"
    crashes="$(sed -n 's/^[[:space:]]*successive crashes = //p' <<< "$job")"  # no such line without a crash
    signal="$(sed -n 's/^[[:space:]]*last terminating signal = //p' <<< "$job")"
    all="$(count_reports mobileactivationd)"
    same="$(count_reports mobileactivationd 369668)"
    if [ "$all" -gt "$same" ]; then fail "$((all - same)) mobileactivationd report(s) this boot, not the known crash"; fi
    if [ "${crashes:-0}" -gt 0 ] && [ "$signal" != "Trace/BPT trap: 5" ]; then
        fail "mobileactivationd crashed $crashes time(s) in a row, last with '${signal:-no signal}', not the known crash"
    elif [ "${crashes:-0}" -gt 0 ] || [ "$same" -gt 0 ]; then
        known "mobileactivationd crashed ${crashes:-0} time(s) in a row in ${runs:-?} launches, $same report(s) this boot:" \
            "it needs a Secure Enclave, and launchd doesn't allow disabling it"
    elif [ -z "$job" ]; then
        info "launchd has no mobileactivationd job, so its crashes can't be counted"
    elif [ "$all" -eq 0 ]; then
        pass "mobileactivationd hasn't crashed (${runs:-?} launches)"
    fi
}
check_activation
check_reports ManagedClient 214200 "Apple's race at login, when login takes longer than 20 seconds"
count="$(count_reports "Setup Assistant")"
if [ "$count" -gt 0 ]; then fail "$count Setup Assistant report(s) this boot"; else pass "no Setup Assistant report this boot"; fi
if [ -n "$files" ]; then
    sed -e 's|.*/||' -e 's/-20[0-9][0-9]-.*//' <<< "$files" | sort | uniq -c | sed 's/^ */INFO  reports this boot: /'
fi

# 3. Setup Assistant
if [ -e /private/var/db/.AppleSetupDone ]; then pass ".AppleSetupDone exists"; else fail ".AppleSetupDone is missing"; fi
if pgrep -f 'Setup Assistant.app/Contents/MacOS/' >/dev/null; then fail "Setup Assistant is running"; else pass "Setup Assistant is not running"; fi
seen="$(sudo -u "$CHECK_USER" defaults read com.apple.SetupAssistant LastSeenBuddyBuildVersion 2>/dev/null)"
if [ "$seen" = "$(sw_vers -buildVersion)" ]; then
    pass "Setup Assistant's panes are marked as seen for this build"
else
    fail "Setup Assistant last seen for build '${seen:-none}'"
fi

# 4. software update: nothing that replaces macOS, but security data still arrives
want() {
    local value
    value="$(defaults read "$SU" "$1" 2>/dev/null)"
    if [ "$value" = "$2" ]; then pass "SoftwareUpdate $1 is $2"; else fail "SoftwareUpdate $1 is '${value:-unset}', not $2"; fi
}
for key in AutomaticDownload AutomaticallyInstallMacOSUpdates CriticalUpdateInstall SplatEnabled; do want "$key" 0; done
for key in ConfigDataInstall DisableSoftwareUpdateBadging; do want "$key" 1; done
if [ "$(defaults read "$SU" AutomaticCheckEnabled 2>/dev/null)" = 0 ]; then
    fail "AutomaticCheckEnabled is off, which stops XProtect data updates"
fi
info "last background check: $(defaults read "$SU" LastBackgroundSuccessfulDate 2>/dev/null || echo never)"
xprotect=/Library/Apple/System/Library/CoreServices/XProtect.bundle/Contents/Info
info "XProtect data version: $(defaults read "$xprotect" CFBundleShortVersionString 2>/dev/null || echo unknown)"

# 5. names and volumes the user can see
for key in ComputerName LocalHostName HostName; do
    value="$(scutil --get "$key" 2>/dev/null)"
    case "$value" in
        *[Rr]avyn*|Apple-Virtual-Machine*) fail "$key is $value" ;;
        *) pass "$key is ${value:-unset}" ;;
    esac
done
full="$(dscl . -read "/Users/$CHECK_USER" RealName | tr '\n' ' ' | sed 's/^RealName: *//')"
case "$full" in *[Rr]avyn*) fail "the account's full name is $full" ;; *) pass "the account's full name is $full" ;; esac
# The list Finder draws the sidebar's Locations from. The mount options don't settle it: a volume that was saved in
# the list earlier is shown although it's mounted nobrowse.
sidebar="$(launchctl asuser "$(id -u "$CHECK_USER")" sudo -u "$CHECK_USER" osascript -l JavaScript - <<'JS'
function run() {
    ObjC.import("Foundation");
    ObjC.import("CoreServices");
    ObjC.bindFunction("LSSharedFileListCreate", ["id", ["void *", "id", "id"]]);
    ObjC.bindFunction("LSSharedFileListCopySnapshot", ["id", ["id", "void *"]]);
    ObjC.bindFunction("LSSharedFileListItemCopyResolvedURL", ["id", ["id", "unsigned int", "void *"]]);
    const list = $.LSSharedFileListCreate(null, $("com.apple.LSSharedFileList.FavoriteVolumes"), $());
    const items = $.LSSharedFileListCopySnapshot(list, null), out = [];
    for (let i = 0; i < items.count; i++) {
        const url = $.LSSharedFileListItemCopyResolvedURL(items.objectAtIndex(i), 3, null);
        if (!url.isNil() && url.isFileURL) out.push(ObjC.unwrap(url.path));
    }
    return out.join("\n");
}
JS
)"
info "Finder's sidebar lists: $(tr '\n' ';' <<< "$sidebar")"
browsable="$(mount | grep ' on /Volumes/' | grep -v nobrowse)"
if [ -z "$sidebar" ]; then
    fail "couldn't read Finder's sidebar (is $CHECK_USER logged in?)"
elif grep -E -q 'Base System|SystemCryptex' <<< "$sidebar"; then
    fail "a system volume is in Finder's sidebar"
elif grep -E -q 'Base System|SystemCryptex' <<< "$browsable"; then
    fail "a system volume is mounted without nobrowse, so Finder will list it"
else
    pass "no system volume in Finder's sidebar"
fi

# 6. the DVFS sweep's job, if it was ever installed
perf="$(awk '$3 == "com.malum.perf-ceilings" { print $2 }' <<< "$listed")"
if [ -n "$perf" ]; then
    if [ "$perf" = 0 ]; then pass "com.malum.perf-ceilings exits cleanly"; else fail "com.malum.perf-ceilings exits with $perf"; fi
    info "its last output: $(tail -n 1 /var/log/malum-perf-ceilings.log 2>/dev/null)"
    info "malum-perf $(codesign -dvvv /usr/local/bin/malum-perf 2>&1 | grep '^CDHash=')"
fi

# 7. XProtect. Its signature never passes a Gatekeeper assessment in this build, so the alert means something asked for one.
if pgrep -x CoreServicesUIAgent >/dev/null; then
    info "CoreServicesUIAgent is running: an alert may be open, look at the screen"
fi
PREDICATE='(process == "syspolicyd" AND eventMessage CONTAINS "XProtect.app")
    OR (process == "CoreServicesUIAgent" AND eventMessage CONTAINS "XProtect")
    OR (process == "PerfPowerServices" AND eventMessage CONTAINS "Exiting due to")
    OR (process == "nsattributedstringagent" AND eventMessage CONTAINS "icon cache")
    OR (process == "ManagedClient" AND eventMessage CONTAINS "mUID")'
info "log lines since boot about XProtect, PerfPowerServices, the icon cache and ManagedClient:"
bounded 60 log show --last boot --style compact --predicate "$PREDICATE" | cut -c1-300 | tail -40

if [ "$FAILS" -eq 0 ]; then result=PASS; else result="$FAILS failure(s)"; fi
echo "RESULT: $result, $KNOWNS known fault(s) remain"
[ "$FAILS" -eq 0 ]
