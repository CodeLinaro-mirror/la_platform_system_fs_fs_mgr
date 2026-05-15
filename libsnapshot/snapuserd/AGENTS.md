# Snapuserd Over View
`snapuserd` is statically linked binary responsible for serving I/O on snapshotted read-only partitions such as system/vendor/product . Normally, these partitions are not snapshotted, and simply mounted as a dm-linear device. Though after OTA, the new android system build is installed on device as snapshotted partitions, and snapuserd would be responsible for serving I/O in this case. The I/O path now looks like:

User Space Application -> kernel -> dm-user/dm-ublk -> snapuserd -> base device/COW

 After the new build is verified to boot correctly, snapuserd will merge snapshots into base device, and mount path is simplified with snapuserd removed in the pipeline.

User Space Application -> kernel -> dm-linear -> base device

## Testing Procedure

This agent guidance provides an automated script to test changes affecting `snapuserd`. It handles building target files, flashing the device, generating and applying an incremental OTA, and evaluating memory (`VmHWM`, `VmRSS`) and I/O bandwidth.

## Prerequisites
- A physical device connected and reachable via `adb` or `fastboot`.
- Environment set up for Android build (`source build/envsetup.sh && lunch <product>`).

## Usage

Execute the provided automation script from the project root. The script supports three modes:

```bash
# Mode 1: Self-OTA (Default)
# Current build is used as both source and target for an incremental OTA.
bash system/fs/fs_mgr/libsnapshot/snapuserd/evaluate_snapuserd_memory.sh --mode self

# Mode 2: Full OTA
# Generates a non-incremental OTA from the current build.
bash system/fs/fs_mgr/libsnapshot/snapuserd/evaluate_snapuserd_memory.sh --mode full

# Mode 3: Custom Target Build
# Generates an incremental OTA from current build to a supplied target files zip.
bash system/fs/fs_mgr/libsnapshot/snapuserd/evaluate_snapuserd_memory.sh --mode custom --target <path_to_target_files.zip>
```

The script performs the following actions:
1. Builds `target-files-package`.
2. Extracts flashable images and flashes the device (if vbmeta digest differs).
3. Generates the OTA based on the selected mode.
   - For `self` and `custom` modes, it skips generation if the base partition hash already matches.
4. Applies the OTA.
5. Runs `dd` to measure I/O bandwidth and captures memory usage from the `snapuserd` process.
