#!/bin/zsh
# Runs inside the macOS runtime when an iOS Simulator window shows up (or via `lsm sim-tune`).
# Ported from WSM 0.2.6 (src/wsm-guest/agent/wsm-sim-tune.sh, Apache-2.0).
# Makes each booted simulated device lighter, once per device: without full GPU acceleration
# behind iOS Simulator, Liquid Glass blurs and iOS background indexing/analysis take most of
# the runtime's CPU.
#
#   lsm-sim-tune.sh   -> "TUNED <udid>" per device changed now
#
# - Reduce Motion and Reduce Transparency (Liquid Glass without its live blurs)
# - search indexing, photo/media analysis, Siri suggestions and Apple Intelligence off
#   (search inside the simulated device finds nothing; apps run as before)
# - Simulator windows without the device bezel (fewer pixels to draw and stream)
# Not the simulator's logging: CoreSimulator rewrites that setting at every boot and refuses to
# boot a device whose setting it can't write.
devices=~/Library/Developer/CoreSimulator/Devices
defaults write com.apple.iphonesimulator ShowChrome -bool false
xcrun simctl list devices booted 2>/dev/null | sed -nE 's/.*\(([0-9A-F-]{36})\) \(Booted\).*/\1/p' | while read -r udid; do
    marker="$devices/$udid/data/Library/Preferences/.lsm-tuned"
    [[ -f "$marker" ]] && continue
    run() { xcrun simctl spawn "$udid" "$@" >/dev/null 2>&1; }
    run defaults write com.apple.Accessibility ReduceMotionEnabled -bool true
    run defaults write com.apple.Accessibility ReduceTransparencyEnabled -bool true
    run defaults write com.apple.Accessibility EnhancedBackgroundContrastEnabled -bool true
    for s in searchd mediaanalysisd mediaanalysisd.service photoanalysisd suggestd siriknowledged \
             spotlightknowledged spotlightknowledged.updater biomesyncd knowledgeconstructiond \
             intelligenceplatformd intelligencetasksd intelligenceflowd intelligencecontextd callintelligenced; do
        run launchctl disable "system/com.apple.$s"
        run launchctl bootout "system/com.apple.$s"
    done
    touch "$marker" && echo "TUNED $udid"
done
# A device still starting is tuned on a later run.
xcrun simctl list devices 2>/dev/null | grep -q "(Booting)" && echo "BOOTING"
exit 0
