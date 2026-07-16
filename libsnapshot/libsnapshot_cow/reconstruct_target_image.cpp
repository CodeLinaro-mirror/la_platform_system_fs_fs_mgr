// Copyright (C) 2024 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <iostream>
#include <string>
#include <vector>
#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <gflags/gflags.h>
#include <libsnapshot/cow_reader.h>
#include "libsnapshot/cow_format.h"

DEFINE_string(source_image, "", "Path to source image");
DEFINE_string(snapshot_file, "", "Path to snapshot COW file");
DEFINE_string(target_image, "", "Path to output reconstructed target image");

namespace android {
namespace snapshot {

using android::base::unique_fd;

bool ReconstructTargetImage() {
    // 1. Open files
    unique_fd source_fd(open(FLAGS_source_image.c_str(), O_RDONLY));
    if (source_fd < 0) {
        PLOG(ERROR) << "Failed to open source image: " << FLAGS_source_image;
        return false;
    }

    unique_fd cow_fd(open(FLAGS_snapshot_file.c_str(), O_RDONLY));
    if (cow_fd < 0) {
        PLOG(ERROR) << "Failed to open snapshot file: " << FLAGS_snapshot_file;
        return false;
    }

    // 2. Parse COW
    CowReader reader;
    if (!reader.Parse(cow_fd)) {
        LOG(ERROR) << "Failed to parse COW file";
        return false;
    }

    const CowHeader& header = reader.GetHeader();
    uint32_t block_size = header.block_size;

    // Determine target size
    uint64_t target_size = 0;
    if (header.prefix.major_version == 3) {
        const CowHeaderV3& header3 = reader.header_v3();
        target_size = header3.op_count_max * block_size;
    }

    uint64_t source_size = lseek(source_fd.get(), 0, SEEK_END);
    if (target_size == 0) {
        // Find max new_block in COW ops
        uint64_t max_new_block = 0;
        auto iter = reader.GetOpIter();
        while (!iter->AtEnd()) {
            const CowOperation* op = iter->Get();
            if (!IsMetadataOp(*op)) {
                if (op->new_block > max_new_block) {
                    max_new_block = op->new_block;
                }
            }
            iter->Next();
        }
        target_size = std::max(source_size, (max_new_block + 1) * block_size);
    }

    LOG(INFO) << "Source size: " << source_size << ", Target size: " << target_size;

    // 3. Open target image for writing (truncate to target_size)
    unique_fd target_fd(open(FLAGS_target_image.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666));
    if (target_fd < 0) {
        PLOG(ERROR) << "Failed to open target image: " << FLAGS_target_image;
        return false;
    }

    if (ftruncate(target_fd.get(), target_size) < 0) {
        PLOG(ERROR) << "Failed to truncate target image to size: " << target_size;
        return false;
    }

    // 4. Initialize target image with source image content (for in-place blocks)
    uint64_t copy_size = std::min(source_size, target_size);
    LOG(INFO) << "Copying base source image to target (size: " << copy_size << ")...";

    std::vector<char> copy_buffer(1024 * 1024); // 1MB buffer
    if (lseek(source_fd.get(), 0, SEEK_SET) < 0) {
        PLOG(ERROR) << "Failed to seek source";
        return false;
    }
    if (lseek(target_fd.get(), 0, SEEK_SET) < 0) {
        PLOG(ERROR) << "Failed to seek target";
        return false;
    }
    uint64_t remaining = copy_size;
    while (remaining > 0) {
        size_t to_read = std::min(remaining, (uint64_t)copy_buffer.size());
        if (!android::base::ReadFully(source_fd, copy_buffer.data(), to_read)) {
            PLOG(ERROR) << "Failed to read from source image";
            return false;
        }
        if (!android::base::WriteFully(target_fd, copy_buffer.data(), to_read)) {
            PLOG(ERROR) << "Failed to write to target image";
            return false;
        }
        remaining -= to_read;
    }

    // 5. Apply COW operations
    LOG(INFO) << "Applying COW operations...";
    auto iter = reader.GetOpIter();
    std::vector<char> block_buffer;

    while (!iter->AtEnd()) {
        const CowOperation* op = iter->Get();
        if (IsMetadataOp(*op)) {
            iter->Next();
            continue;
        }

        uint64_t target_offset = (uint64_t)op->new_block * block_size;

        if (op->type() == kCowZeroOp) {
            block_buffer.assign(block_size, 0);
            if (!android::base::WriteFullyAtOffset(target_fd, block_buffer.data(),
                                                   block_size, target_offset)) {
                PLOG(ERROR) << "Failed to write zero block at offset " << target_offset;
                return false;
            }
        } else if (op->type() == kCowReplaceOp) {
            size_t data_size = CowOpCompressionSize(op, block_size);
            block_buffer.resize(data_size);
            if (reader.ReadData(op, block_buffer.data(), data_size) < 0) {
                LOG(ERROR) << "Failed to read replace data for block " << op->new_block;
                return false;
            }
            if (!android::base::WriteFullyAtOffset(target_fd, block_buffer.data(),
                                                   data_size, target_offset)) {
                PLOG(ERROR) << "Failed to write replace block at offset " << target_offset;
                return false;
            }
        } else if (op->type() == kCowCopyOp) {
            uint64_t source_offset = op->source() * block_size;
            block_buffer.resize(block_size);
            if (!android::base::ReadFullyAtOffset(source_fd, block_buffer.data(),
                                                  block_size, source_offset)) {
                PLOG(ERROR) << "Failed to read source block at offset " << source_offset;
                return false;
            }
            if (!android::base::WriteFullyAtOffset(target_fd, block_buffer.data(),
                                                   block_size, target_offset)) {
                PLOG(ERROR) << "Failed to write copy block at offset " << target_offset;
                return false;
            }
        } else if (op->type() == kCowXorOp) {
            LOG(ERROR) << "XOR op encountered, not supported yet";
            return false;
        }

        iter->Next();
    }

    LOG(INFO) << "Reconstruction complete!";
    return true;
}

} // namespace snapshot
} // namespace android

int main(int argc, char* argv[]) {
    gflags::ParseCommandLineFlags(&argc, &argv, true);

    if (FLAGS_source_image.empty() || FLAGS_snapshot_file.empty() || FLAGS_target_image.empty()) {
        std::cerr << "Usage: reconstruct_target_image --source-image <source> "
                     "--snapshot-file <cow> --target-image <target>\n";
        return 1;
    }

    if (!android::snapshot::ReconstructTargetImage()) {
        return 1;
    }
    return 0;
}
