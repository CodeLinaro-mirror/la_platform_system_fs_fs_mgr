================================================================================
          PULL-BASED OTA & REMOTE BISECTION WORKFLOW GUIDE (README.txt)
================================================================================

1. INTRODUCTION
---------------
The Pull-based OTA & Remote Bisection workflow enables Android developers to
incrementally flash local physical devices or perform culprit finding/bisection
against remote builds (e.g., go/ab) WITHOUT downloading full multi-gigabyte
target images.

By leveraging target partition verity Merkle tree hashes (.pb files) and our
custom on-the-fly sparse reader, the local host can determine which exact 4KB
blocks have changed relative to its older local source image, request ONLY those
modified blocks from the remote server, and reconstruct a byte-identical target
image locally.

================================================================================
2. BUILDING THE TOOLS
================================================================================
Compile both host-side tools from your lunched Android build environment:

    $ m create_snapshot reconstruct_target_image

Binaries are generated at:
  - out/host/linux-x86/bin/create_snapshot
  - out/host/linux-x86/bin/reconstruct_target_image

================================================================================
3. STEP-BY-STEP PULL WORKFLOW
================================================================================
Assume:
  - Local Host has an older local image:         source.img
  - Remote Server (go/ab) has the latest build:  target.img

--------------------------------------------------------------------------------
STEP 0 [REMOTE SERVER]: Extract Target Merkle Tree (.pb)
--------------------------------------------------------------------------------
On the build server, extract the verity Merkle tree SHA256 hashes of target.img:

    $ create_snapshot \
        --source=target.img \
        --extract_verity=target.pb

* Network Action: Download target.pb (~8-9 MB of hashes) to your local host.

--------------------------------------------------------------------------------
STEP 1 [LOCAL HOST]: Identify & Dump REPLACE Block Numbers
--------------------------------------------------------------------------------
Compare local source.img against the remote target.pb hashes. The tool identifies
all COPY and ZERO blocks, and dumps the indices of all REPLACE (modified/new)
blocks to a text file (one block index per line):

    $ create_snapshot \
        --source=source.img \
        --target=target.pb \
        --target_merkle_tree \
        --dump_replace_blocks=replace_blocks.txt

* Network Action: Send replace_blocks.txt (a few KB of text) to the remote server.

--------------------------------------------------------------------------------
STEP 2 [REMOTE SERVER]: Extract REPLACE Blocks into replace.img
--------------------------------------------------------------------------------
On the remote server, extract ONLY the 4KB data blocks listed in replace_blocks.txt
from target.img into a compact packed binary file (replace.img):

    $ create_snapshot \
        --source=target.img \
        --replace_block_list=replace_blocks.txt \
        --extract_replace_blocks=replace.img

* Example: If replace_blocks.txt lists 6 blocks, replace.img is exactly 24,576 bytes.
* Network Action: Download replace.img (~few KB/MB) to your local host.

--------------------------------------------------------------------------------
STEP 3 [LOCAL HOST]: Generate Complete COW Patch (.cow)
--------------------------------------------------------------------------------
With target.pb and the downloaded replace.img, generate a standard COW patch:

    $ create_snapshot \
        --source=source.img \
        --target=target.pb \
        --target_merkle_tree \
        --replace_blocks_data=replace.img \
        --output_file=patch.cow \
        --inplace_copy_ops

--------------------------------------------------------------------------------
STEP 4 [LOCAL HOST]: Reconstruct Target Image
--------------------------------------------------------------------------------
Use standard reconstruct_target_image to reconstruct the RAW target image from
source.img and patch.cow:

    $ reconstruct_target_image \
        --source-image=source.img \
        --snapshot-file=patch.cow \
        --target-image=reconstructed_target.img

--------------------------------------------------------------------------------
STEP 5 [LOCAL HOST]: Verify Integrity
--------------------------------------------------------------------------------
Verify that the reconstructed image matches the SHA256 sum of original target.img:

    $ sha256sum reconstructed_target.img target.img

================================================================================
