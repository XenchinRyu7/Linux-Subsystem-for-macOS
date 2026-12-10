#!/bin/zsh
# Runs inside the macOS runtime when an app was opened but no window came (or via `lsm app-check`).
# Ported from WSM 0.2.6 (src/wsm-guest/agent/wsm-app-check.sh, Apache-2.0).
#
#   lsm-app-check.sh </Applications/Some.app>
#   -> CHECK <reason> <detail...>
#
# Reasons: running (it runs, maybe a menu bar app or a window still loading), crashed, arm64
# (Apple silicon only), needs-macos (newer macOS than the runtime's), damaged, missing, unknown.
setopt NULL_GLOB
app="$1"
[[ -d "$app" ]] || { echo "CHECK missing $app"; exit 0; }
plist="$app/Contents/Info.plist"
exe_name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$plist" 2>/dev/null)
exe="$app/Contents/MacOS/$exe_name"
[[ -n "$exe_name" && -f "$exe" ]] || { echo "CHECK damaged no executable in the app"; exit 0; }

if pgrep -f "$app/Contents/MacOS/" >/dev/null 2>&1; then
    agent=$(/usr/libexec/PlistBuddy -c 'Print :LSUIElement' "$plist" 2>/dev/null)
    [[ "$agent" == "true" || "$agent" == "1" ]] && { echo "CHECK running menu-bar"; exit 0; }
    echo "CHECK running window"; exit 0
fi

archs=$(lipo -archs "$exe" 2>/dev/null)
if [[ -n "$archs" && "$archs" != *x86_64* ]]; then echo "CHECK arm64 $archs"; exit 0; fi

need=$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "$plist" 2>/dev/null)
have=$(sw_vers -productVersion)
if [[ -n "$need" ]]; then
    newer=$(printf '%s\n%s\n' "$need" "$have" | sort -t. -k1,1n -k2,2n -k3,3n | tail -1)
    if [[ "$newer" == "$need" && "$need" != "$have" ]]; then echo "CHECK needs-macos $need $have"; exit 0; fi
fi

# A crash report written in the last 3 minutes.
for f in $(ls -t ~/Library/Logs/DiagnosticReports/"$exe_name"*.ips /Library/Logs/DiagnosticReports/"$exe_name"*.ips 2>/dev/null | head -1); do
    age=$(( $(date +%s) - $(stat -f %m "$f") ))
    (( age < 180 )) || continue
    body=$(mktemp /tmp/lsm-ips.XXXXXX)
    tail -n +2 "$f" > "$body"
    kind=$(plutil -extract exception.type raw -o - "$body" 2>/dev/null)
    why=$(plutil -extract termination.indicator raw -o - "$body" 2>/dev/null)
    lib=$(plutil -extract termination.details.0 raw -o - "$body" 2>/dev/null)
    rm -f "$body"
    echo "CHECK crashed ${kind:-crash} ${why} ${lib}" | tr '\n' ' '; echo; exit 0
done

if ! codesign --verify "$app" >/dev/null 2>&1; then echo "CHECK damaged signature"; exit 0; fi
echo "CHECK unknown"
