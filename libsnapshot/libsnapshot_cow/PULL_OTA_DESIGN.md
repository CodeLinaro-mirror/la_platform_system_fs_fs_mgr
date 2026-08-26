# Pull-Based OTA and Remote Bisection Design

## 1. Overview & Motivation
In standard Push-based OTA snapshot generation (`create_snapshot`), the local host must have access to both the full `source.img` and full `target.img` (or the verity Merkle tree `.pb` hash file of `source.img`).

For **Pull-based OTA** (e.g. bisection against remote builds on `go/ab` or incrementally flashing local devices without downloading multi-gigabyte target images), we need the inverse workflow:
*   The local host has the older local image (`source.img`).
*   The remote server (`go/ab`) has the new target image (`target.img`).
*   Instead of downloading the full `target.img` (3–5 GB), the host only downloads:
    1.  The target verity Merkle tree hashes (`target.pb`, a few MBs).
    2.  The exact 4KB blocks in `target.img` that are new/replaced (`replace.img`, typically a few MBs for incremental updates).

---

## 2. Architecture & Data Flow

```
[Remote Server: go/ab]                              [Local Host]
 0. target.img                                       source.img (old local image)
 1. Extract target.pb ----(Pull target.pb)---------> 2. Compare source.img vs target.pb
                                                        -> Dump replace_blocks.txt
 3. Extract replace.img <-(Send replace_blocks.txt)-    (indices of REPLACE blocks)
    from target.img
 4. replace.img ----------(Pull replace.img)-------> 5. Generate patch.cow
                                                        (source.img + target.pb + replace.img)
                                                     6. reconstruct_target_image
                                                        (source.img + patch.cow -> target.img)
```

---

## 3. Step-by-Step Workflow

### Step 0 (Remote Server): Extract Target Merkle Tree (`target.pb`)
The remote server extracts the verity Merkle tree SHA256 hashes for all 4KB blocks in `target.img`:
```bash
create_snapshot --source=target.img --extract_verity=target.pb
```
*   **Network Action**: Download `target.pb` from `go/ab` to the local host.

### Step 1 (Local Host): Identify & Dump `REPLACE` Block Indices
The local host compares `source.img` against `target.pb` using `--target_merkle_tree`:
*   `COPY` blocks: Target hash matches a source block hash.
*   `ZERO` blocks: Target hash is all zeroes.
*   `REPLACE` blocks: Target hash is new/unknown in source.

The block indices of all `REPLACE` blocks are dumped to a text file (one block index per line):
```bash
create_snapshot \
  --source=source.img \
  --target=target.pb \
  --target_merkle_tree \
  --dump_replace_blocks=replace_blocks.txt
```
*   **Network Action**: Send `replace_blocks.txt` to the remote server (`go/ab`).

### Step 2 (Remote Server): Extract Intermediate `REPLACE` Blocks (`replace.img`)
The remote server reads `target.img` at each 4KB block index listed in `replace_blocks.txt` and appends them sequentially into an intermediate packed binary image (`replace.img`):
```bash
create_snapshot \
  --source=target.img \
  --replace_block_list=replace_blocks.txt \
  --extract_replace_blocks=replace.img
```
*   *Note*: If `replace_blocks.txt` contains `N` block indices, `replace.img` is exactly `N * 4096` bytes.
*   **Network Action**: Download `replace.img` from `go/ab` to the local host.

### Step 3 (Local Host): Generate Complete COW Patch (`patch.cow`)
The local host generates a standard, valid COW patch file (`patch.cow`) using `source.img`, `target.pb`, and the downloaded `replace.img`:
```bash
create_snapshot \
  --source=source.img \
  --target=target.pb \
  --target_merkle_tree \
  --replace_blocks_data=replace.img \
  --output_file=patch.cow \
  --inplace_copy_ops
```
*   When a `REPLACE` block is encountered during COW generation, `create_snapshot` reads the next 4KB block from `replace.img` as its data payload.

### Step 4 (Local Host): Reconstruct `target.img`
Because `patch.cow` generated in Step 3 is a standard COW file, `reconstruct_target_image` operates unchanged:
```bash
reconstruct_target_image \
  --source-image=source.img \
  --snapshot-file=patch.cow \
  --target-image=reconstructed_target.img
```

---

## 4. New CLI Flags in `create_snapshot`
*   `--target_merkle_tree`: Treats `--target` as a verity `.pb` hash file (`target.pb`) while `--source` is a partition image (`source.img`).
*   `--dump_replace_blocks=<file.txt>`: Dumps ascending block indices of all `REPLACE` blocks to a text file (one per line).
*   `--extract_replace_blocks=<replace.img>`: Extracts 4KB blocks from `--source=<target.img>` at the indices listed in `--replace_block_list=<file.txt>` into `<replace.img>`.
*   `--replace_block_list=<file.txt>`: Input text file containing block indices to extract for `--extract_replace_blocks`.
*   `--replace_blocks_data=<replace.img>`: Provides packed 4KB binary data for `REPLACE` ops when writing a COW patch with `--target_merkle_tree`.
