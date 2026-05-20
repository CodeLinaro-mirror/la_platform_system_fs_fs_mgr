#!/bin/bash
set -e

# evaluate_snapuserd_memory.sh
# Automates building, flashing, OTA application, and snapuserd memory/IO evaluation.

function usage() {
    echo "Usage: $0 [--mode <full|self|custom>] [--target <target_file>]"
    echo "  --mode full: Full OTA mode. Generates a non-incremental OTA from current build."
    echo "  --mode self: Self-OTA mode (default). Generates incremental OTA where current build is both source and target."
    echo "  --mode custom: Custom target build. Generates incremental OTA from current build to a supplied target file."
    echo "  --target <file>: Required for custom mode. Path to the target files zip."
    exit 1
}

MODE="self"
CUSTOM_TARGET=""

while [[ $# -gt 0 ]]; do
    case $1 in
        --mode)
            MODE="$2"
            shift 2
            ;;
        --target)
            CUSTOM_TARGET="$2"
            shift 2
            ;;
        -h|--help)
            usage
            ;;
        *)
            echo "Unknown option: $1"
            usage
            ;;
    esac
done

if [ "$MODE" == "custom" ] && [ -z "$CUSTOM_TARGET" ]; then
    echo "Error: --target is required for custom mode."
    usage
fi

if [ -z "$TARGET_PRODUCT" ]; then
    echo "Error: TARGET_PRODUCT is not set. Please run lunch (e.g., 'source build/envsetup.sh && lunch <product>')."
    exit 1
fi

echo "=========================================="
echo "1. Building target-files-package..."
echo "=========================================="
# Build the full target files package. This is required for generating OTA packages.
m target-files-package

TARGET_FILES=$(ls $OUT/obj/PACKAGING/target_files_intermediates/*target_files*.zip | head -n 1)

if [ -z "$TARGET_FILES" ]; then
    echo "Error: Could not find target files zip."
    exit 1
fi

IMG_ZIP="$OUT/flash_img.zip"
OTA_ZIP="$OUT/ota.zip"

echo "=========================================="
echo "2. Creating image zip..."
echo "=========================================="
# Extract images from the target files package to create a flashable zip.
img_from_target_files -v "$TARGET_FILES" "$IMG_ZIP"

echo "=========================================="
echo "3. Checking if flashing is required..."
echo "=========================================="

VBMETA_IMG="${TARGET_FILES%.zip}/IMAGES/vbmeta.img"
LOCAL_DIGEST=$(avbtool calculate_vbmeta_digest --image "$VBMETA_IMG")
REMOTE_DIGEST=$(adb shell getprop ro.boot.vbmeta.digest | tr -d '\r')

if [ "$LOCAL_DIGEST" == "$REMOTE_DIGEST" ]; then
    echo "vbmeta digests match ($LOCAL_DIGEST). Skipping flashing."
else
    echo "vbmeta digests do not match."
    echo "Local:  $LOCAL_DIGEST"
    echo "Remote: $REMOTE_DIGEST"
    echo "Rebooting to bootloader and flashing..."
    adb reboot bootloader
    fastboot update "$IMG_ZIP"
fi

echo "Waiting for adb device..."
adb wait-for-device
adb root || true
adb wait-for-device

echo "=========================================="
echo "4. Generating OTA (Mode: $MODE)..."
echo "=========================================="

REGENERATE_OTA=true

if [ "$MODE" != "full" ]; then
    if [ -f "$OTA_ZIP" ]; then
        echo "Checking if current product partition matches $OTA_ZIP..."
        # Query ota-dump output using jq to robustly extract the product partition hash
        EXPECTED_HASH=$(ota-dump "$OTA_ZIP" | jq -r '.partitions[]? | select(.partition_name == "product") | .old_partition_info.hash' | tr '[:upper:]' '[:lower:]')
        CURRENT_HASH=$(adb shell "sha256sum /dev/block/mapper/product$(adb shell getprop ro.boot.slot_suffix | tr -d '\r')" | awk '{print $1}')

        if [ -n "$EXPECTED_HASH" ] && [ "$EXPECTED_HASH" == "$CURRENT_HASH" ]; then
            echo "Hashes match ($CURRENT_HASH). Skipping OTA generation."
            REGENERATE_OTA=false
        else
            echo "Hashes do not match or could not be determined."
            echo "Expected: $EXPECTED_HASH"
            echo "Current:  $CURRENT_HASH"
        fi
    fi
fi

if [ "$REGENERATE_OTA" == "true" ]; then
    case $MODE in
        full)
            echo "Generating full OTA..."
            (cd $ANDROID_BUILD_TOP && ota_from_target_files -v --partial=product --compressor_types=bz2 "$TARGET_FILES" "$OTA_ZIP")
            ;;
        self)
            echo "Generating incremental self-OTA..."
            (cd $ANDROID_BUILD_TOP && ota_from_target_files -v -i "$TARGET_FILES" --partial=product --chunk_size=32M --compressor_types=bz2 "$TARGET_FILES" "$OTA_ZIP")
            ;;
        custom)
            echo "Generating incremental OTA to $CUSTOM_TARGET..."
            (cd $ANDROID_BUILD_TOP && ota_from_target_files -v --downgrade --vabc_downgrade -i "$TARGET_FILES" --partial=product --chunk_size=32M --compressor_types=bz2 "$CUSTOM_TARGET" "$OTA_ZIP")
            ;;
    esac
fi

echo "Waiting for device to fully boot..."
while [ "$(adb shell getprop sys.boot_completed | tr -d '\r')" != "1" ]; do
    sleep 1
done
echo "Device booted successfully."

echo "=========================================="
echo "5. Applying OTA..."
echo "=========================================="
# Set update-engine to foreground task profile to ensure it has priority.
UE_PID=$(adb shell pidof update_engine | tr -d '\r')
if [ -n "$UE_PID" ]; then
    echo "Setting update_engine (PID $UE_PID) to SCHED_SP_FOREGROUND... This will install OTA faster, don't do performance evaluation with this enabled."
    adb shell task_profiles $UE_PID SCHED_SP_FOREGROUND
fi

# update-engine might still take a bit of time after boot complete to finish
# initialization.
sleep 3

# Apply the generated OTA update to the device using the update_device.py script.
adb shell update_engine_client --reset_status
python3 $ANDROID_BUILD_TOP/system/update_engine/scripts/update_device.py --no-postinstall --no-slot-switch "$OTA_ZIP"

echo "=========================================="
echo "6. Evaluating Memory and I/O..."
echo "=========================================="
# Determine target slot
SLOT_SUFFIX=$(adb shell getprop ro.boot.slot_suffix | tr -d '\r')
if [ "$SLOT_SUFFIX" == "_a" ]; then
    TARGET_SLOT="b"
else
    TARGET_SLOT="a"
fi

echo "Detected current slot: $SLOT_SUFFIX. Target partition: product_$TARGET_SLOT"

# Map snapshots
echo "Mapping snapshots..."
adb shell snapshotctl map

# Drop caches
echo "Dropping caches..."
adb shell "echo 3 > /proc/sys/vm/drop_caches"

# Run dd and measure bandwidth
DEVICE="/dev/block/mapper/product_$TARGET_SLOT"
echo "Running dd on $DEVICE..."
DD_OUTPUT=$(adb shell dd if=$DEVICE of=/dev/null bs=4096 2>&1)
echo "$DD_OUTPUT"

# Capture snapuserd memory usage
PIDS=$(adb shell pidof snapuserd | tr -d '\r')

if [ -z "$PIDS" ]; then
    echo "Error: snapuserd process not found."
else
    for PID in $PIDS; do
        echo "Memory usage for snapuserd (PID $PID):"
        adb shell cat /proc/$PID/status | grep -E "VmHWM|VmRSS"
    done
fi

# Extract bandwidth from dd output
BANDWIDTH=$(echo "$DD_OUTPUT" | grep -oE "[0-9.]+ [MGk]B/s")
echo "Recorded I/O Bandwidth: $BANDWIDTH"
echo "=========================================="
echo "Evaluation Complete."
