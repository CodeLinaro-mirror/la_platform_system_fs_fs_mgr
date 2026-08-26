#!/usr/bin/env python3
"""
Test script for verifying the Pull-based OTA and Remote Bisection Workflow.

Tests the complete 4-step pull workflow:
  0. Extract verity Merkle tree (target.pb) from target image.
  1. Dump REPLACE block numbers (--dump_replace_blocks) by comparing source.img vs target.pb.
  2. Extract REPLACE blocks (--extract_replace_blocks) from target.img into replace.img.
  3. Generate COW patch (--replace_blocks_data) using source.img, target.pb, and replace.img.
  4. Reconstruct target image and verify SHA256 matches original target.img.

Usage:
  python3 test_pull_workflow.py [--image <path_to_avb_image>] [--output-dir <dir>]
"""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile


def find_binary(name, flag_val=None):
    if flag_val and os.path.isfile(flag_val):
        return flag_val
    which_path = shutil.which(name)
    if which_path:
        return which_path
    build_top = os.environ.get("ANDROID_BUILD_TOP")
    if build_top:
        candidate = os.path.join(build_top, "out/host/linux-x86/bin", name)
        if os.path.isfile(candidate):
            return candidate
    host_out = os.environ.get("ANDROID_HOST_OUT")
    if host_out:
        candidate = os.path.join(host_out, "bin", name)
        if os.path.isfile(candidate):
            return candidate
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.abspath(os.path.join(script_dir, "../../../../.."))
    candidate = os.path.join(repo_root, "out/host/linux-x86/bin", name)
    if os.path.isfile(candidate):
        return candidate
    return None


def find_default_image(flag_val=None):
    if flag_val and os.path.isfile(flag_val):
        return flag_val
    product_out = os.environ.get("ANDROID_PRODUCT_OUT") or os.environ.get("OUT")
    if product_out:
        for img_name in ["vendor.img", "system.img", "product.img"]:
            candidate = os.path.join(product_out, img_name)
            if os.path.isfile(candidate):
                return candidate
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.abspath(os.path.join(script_dir, "../../../../.."))
    for prod in ["mustang"]:
        for img_name in ["vendor.img", "system.img", "product.img"]:
            candidate = os.path.join(repo_root, f"out/target/product/{prod}", img_name)
            if os.path.isfile(candidate):
                return candidate
    return None


def run_cmd(cmd):
    print("Running:", " ".join(cmd))
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        print("ERROR executing command:", " ".join(cmd))
        print("STDOUT:", res.stdout)
        print("STDERR:", res.stderr)
        sys.exit(1)
    return res.stdout


def compute_sha256(filepath):
    h = hashlib.sha256()
    with open(filepath, "rb") as f:
        while True:
            chunk = f.read(1048576)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


SALT_TARGET = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
SALT_SOURCE = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"


def get_avb_info(avbtool_bin, image_path):
    output = run_cmd([avbtool_bin, "info_image", "--image", image_path])
    info = {}
    for line in output.splitlines():
        if ":" in line:
            parts = line.split(":", 1)
            key = parts[0].strip()
            val = parts[1].strip()
            info[key] = val
    return info


def resign_image(avbtool_bin, image_path, original_size, partition_size, partition_name, salt):
    with open(image_path, "r+b") as f:
        f.truncate(original_size)

    host_bin = os.path.dirname(avbtool_bin)
    env = os.environ.copy()
    env["PATH"] = f"{host_bin}:{env.get('PATH', '')}"

    res = subprocess.run([
        avbtool_bin, "add_hashtree_footer",
        "--image", image_path,
        "--partition_size", str(partition_size),
        "--partition_name", partition_name,
        "--hash_algorithm", "sha256",
        "--salt", salt
    ], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if res.returncode != 0:
        print("ERROR executing avbtool add_hashtree_footer:")
        print("STDOUT:", res.stdout)
        print("STDERR:", res.stderr)
        sys.exit(1)


def prepare_images(original_target, target_img, source_img, diff_salts=False, avbtool_bin=None):
    print("=== Preparing Test Images ===")
    print(f"Using input image: {original_target}")
    print(f"Copying {original_target} to {target_img}...")
    with open(original_target, "rb") as f_in, open(target_img, "wb") as f_out:
        while True:
            chunk = f_in.read(1048576)
            if not chunk:
                break
            f_out.write(chunk)

    if diff_salts and avbtool_bin:
        avb_info = get_avb_info(avbtool_bin, original_target)
        partition_size = int(avb_info["Image size"].replace("bytes", "").strip())
        original_size = int(avb_info["Original image size"].replace("bytes", "").strip())
        partition_name = avb_info.get("Partition Name", "vendor")
        resign_image(avbtool_bin, target_img, original_size, partition_size, partition_name, SALT_TARGET)
        print(f"Target Image Re-signed with Salt: {SALT_TARGET}")

    print(f"Creating {source_img} by modifying blocks...")
    shutil.copy2(target_img, source_img)

    block_size = 4096
    modified_blocks = [10, 25, 100, 200, 500, 1000]

    if diff_salts and avbtool_bin:
        with open(source_img, "r+b") as f:
            f.truncate(original_size)
            for idx, blk in enumerate(modified_blocks):
                f.seek(blk * block_size)
                f.write(bytes([(idx + 1) * 0x33 % 256] * block_size))
        resign_image(avbtool_bin, source_img, original_size, partition_size, partition_name, SALT_SOURCE)
        print(f"Source Image Re-signed with Salt: {SALT_SOURCE}")
    else:
        with open(source_img, "r+b") as f:
            for idx, blk in enumerate(modified_blocks):
                f.seek(blk * block_size)
                f.write(bytes([(idx + 1) * 0x11 % 256] * block_size))

    print(f"Test images prepared (modified blocks: {modified_blocks}).")
    return modified_blocks


def main():
    parser = argparse.ArgumentParser(
            description="Test Pull-based OTA and Remote Bisection workflow.")
    parser.add_argument("--image",
                        help="Path to input AVB-signed partition image (e.g. vendor.img)")
    parser.add_argument("--diff-salts", action="store_true",
                        help="Test workflow with different source and target AVB salts")
    parser.add_argument("--create-snapshot-bin", help="Path to create_snapshot binary")
    parser.add_argument("--reconstruct-bin", help="Path to reconstruct_target_image binary")
    parser.add_argument("--avbtool-bin", help="Path to avbtool binary")
    parser.add_argument("--output-dir", help="Directory for temporary test files")
    parser.add_argument("--keep", action="store_true",
                        help="Keep temporary output directory after test")
    args = parser.parse_args()

    create_snapshot_bin = find_binary("create_snapshot", args.create_snapshot_bin)
    reconstruct_bin = find_binary("reconstruct_target_image", args.reconstruct_bin)
    avbtool_bin = find_binary("avbtool", args.avbtool_bin)
    input_image = find_default_image(args.image)

    if not create_snapshot_bin:
        print("Error: create_snapshot binary not found. Specify --create-snapshot-bin or run "
              "'m create_snapshot'.")
        sys.exit(1)
    if not reconstruct_bin:
        print("Error: reconstruct_target_image binary not found. Specify --reconstruct-bin or run "
              "'m reconstruct_target_image'.")
        sys.exit(1)
    if not input_image:
        print("Error: Input AVB image not found. Specify --image <path_to_image>.")
        sys.exit(1)

    temp_dir = args.output_dir
    created_temp = False
    if not temp_dir:
        temp_dir = tempfile.mkdtemp(prefix="pull_ota_test_")
        created_temp = True
    else:
        os.makedirs(temp_dir, exist_ok=True)

    try:
        target_img = os.path.join(temp_dir, "pull_target.img")
        source_img = os.path.join(temp_dir, "pull_source.img")
        target_pb = os.path.join(temp_dir, "pull_target.pb")
        replace_list = os.path.join(temp_dir, "replace_blocks.txt")
        replace_img = os.path.join(temp_dir, "replace.img")
        cow_patch = os.path.join(temp_dir, "pull_patch.cow")
        reconstructed_img = os.path.join(temp_dir, "reconstructed_pull_target.img")

        modified_blocks = prepare_images(input_image, target_img, source_img,
                                         diff_salts=args.diff_salts, avbtool_bin=avbtool_bin)

        print("\n=== Step 0 (Remote): Extract Merkle Tree from target.img ===")
        run_cmd([
            create_snapshot_bin,
            f"--source={target_img}",
            f"--extract_verity={target_pb}"
        ])
        pb_size = os.path.getsize(target_pb)
        print(f"Extracted target.pb successfully (size: {pb_size} bytes)")

        print("\n=== Step 1 (Local): Identify & Dump REPLACE Block Numbers ===")
        run_cmd([
            create_snapshot_bin,
            f"--source={source_img}",
            f"--target={target_pb}",
            "--target_merkle_tree",
            f"--dump_replace_blocks={replace_list}"
        ])
        with open(replace_list, "r") as f:
            lines = [line.strip() for line in f if line.strip()]
        print(f"Dumped REPLACE blocks to {replace_list} (found {len(lines)} replace blocks)")
        print("Sample blocks in replace list:", lines[:10])
        for blk in modified_blocks:
            assert str(blk) in lines, f"Expected modified block {blk} in replace list!"

        print("\n=== Step 2 (Remote): Extract REPLACE Blocks into replace.img ===")
        run_cmd([
            create_snapshot_bin,
            f"--source={target_img}",
            f"--replace_block_list={replace_list}",
            f"--extract_replace_blocks={replace_img}"
        ])
        replace_size = os.path.getsize(replace_img)
        expected_size = len(lines) * 4096
        print(f"Extracted replace.img successfully (size: {replace_size} bytes, expected: "
              f"{expected_size} bytes)")
        assert replace_size == expected_size, (
                f"Mismatch in replace.img size: {replace_size} vs {expected_size}")

        print("\n=== Step 3 (Local): Generate Complete COW Patch ===")
        run_cmd([
            create_snapshot_bin,
            f"--source={source_img}",
            f"--target={target_pb}",
            "--target_merkle_tree",
            f"--replace_blocks_data={replace_img}",
            f"--output_file={cow_patch}",
            "--inplace_copy_ops"
        ])
        cow_size = os.path.getsize(cow_patch)
        print(f"Generated complete COW patch {cow_patch} successfully (size: {cow_size} bytes)")

        print("\n=== Step 4 (Local): Reconstruct target.img ===")
        run_cmd([
            reconstruct_bin,
            f"--source-image={source_img}",
            f"--snapshot-file={cow_patch}",
            f"--target-image={reconstructed_img}"
        ])

        print("\n=== Step 5: Verify SHA256 Integrity ===")
        sha_original = compute_sha256(target_img)
        sha_reconstructed = compute_sha256(reconstructed_img)
        print("Original Target SHA256:     ", sha_original)
        print("Reconstructed Target SHA256:", sha_reconstructed)

        if sha_original == sha_reconstructed:
            print("\nSUCCESS: Pull-based OTA workflow reconstructed the target image identically!")
        else:
            print("\nFAILURE: SHA256 mismatch!")
            sys.exit(1)

    finally:
        if created_temp and not args.keep:
            shutil.rmtree(temp_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
