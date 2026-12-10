#!/bin/zsh
# Makes the runtime's disk image small. Runs inside macOS (runtime user, passwordless sudo).
# 1. Deletes what a hidden runtime never needs: installer leftovers, downloaded AI/Siri models,
#    aerial wallpapers, caches, old logs, swap/sleep images.
# 2. Fills the free space with zeros and deletes that file again. QEMU runs the disk with
#    detect-zeroes=unmap, so the zeros cost nothing and mark every free block as empty; a
#    `qemu-img convert` afterwards keeps only real data.
setopt NULL_GLOB
say() { echo "shrink: $*"; }
before=$(df -k /System/Volumes/Data | awk 'NR==2 {print $3}')

say "removing leftovers"
sudo rm -rf "/macOS Install Data" /Applications/Install\ macOS*.app "/System/Volumes/Data/macOS Install Data" 2>/dev/null
# The installer moves its own 17 GB "Install macOS" app aside here after setup. The empty
# top folder is SIP-protected and stays; everything inside it can go.
sudo rm -rf "/System/Volumes/Data/Previous Content/"* 2>/dev/null
sudo rm -rf /Library/Updates/* /private/var/db/softwareupdate/* 2>/dev/null
# On-demand assets: Apple Intelligence / Siri / dictation models, voices, aerials.
sudo rm -rf /System/Library/AssetsV2/com_apple_MobileAsset_UAF_* /System/Library/AssetsV2/com_apple_MobileAsset_Trial* \
            /System/Library/AssetsV2/com_apple_MobileAsset_VoiceServices* /System/Library/AssetsV2/com_apple_MobileAsset_Speech* \
            /System/Library/AssetsV2/com_apple_MobileAsset_LinguisticData* 2>/dev/null
sudo rm -rf /private/var/MobileAsset/AssetsV2/com_apple_MobileAsset_UAF_* /private/var/MobileAsset/AssetsV2/com_apple_MobileAsset_Trial* 2>/dev/null
sudo rm -rf "/Library/Application Support/com.apple.idleassetsd/Customer/"* 2>/dev/null
# Logs. Caches stay: they're small, and deleting them made macOS rebuild its font and system
# caches at the next boot (minutes of full CPU, app launches 10 s instead of 2).
sudo log erase --all >/dev/null 2>&1
sudo rm -rf /private/var/log/*.gz /private/var/log/asl/*.asl /Library/Logs/DiagnosticReports/* ~/Library/Logs/* 2>/dev/null
sudo mdutil -a -i off >/dev/null 2>&1; sudo mdutil -a -E >/dev/null 2>&1
sudo rm -f /private/var/vm/sleepimage 2>/dev/null
# Local snapshots hold deleted data alive.
for s in $(tmutil listlocalsnapshotdates / 2>/dev/null | grep -E '^[0-9]'); do sudo tmutil deletelocalsnapshots $s >/dev/null 2>&1; done
sync
after=$(df -k /System/Volumes/Data | awk 'NR==2 {print $3}')
say "freed $(( (before - after) / 1024 )) MB"

# --leftovers-only: run after setup, without the slow zero fill (that's only worth it right
# before compacting the image offline).
[[ "$1" == --leftovers-only ]] && { say "done; data volume uses $(df -h /System/Volumes/Data | awk 'NR==2 {print $3}')"; exit 0; }

say "zeroing free space"
Z=/private/var/tmp/lsm-zero
sudo dd if=/dev/zero of=$Z bs=16m 2>/dev/null   # stops when the disk is full
sync
sudo rm -f $Z
sync
say "done; data volume uses $(df -h /System/Volumes/Data | awk 'NR==2 {print $3}')"
