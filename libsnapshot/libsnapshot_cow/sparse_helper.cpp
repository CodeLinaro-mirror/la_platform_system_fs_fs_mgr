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

#include "sparse_helper.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <algorithm>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>

namespace android {
namespace snapshot {

// Android sparse image format definitions
#define SPARSE_HEADER_MAGIC 0xed26ff3a
#define SPARSE_HEADER_MAJOR_VER 1

struct sparse_header {
    uint32_t magic;          /* 0xed26ff3a */
    uint16_t major_version;  /* (0x0001) */
    uint16_t minor_version;  /* (0x0000) */
    uint16_t file_hdr_sz;    /* 28 bytes for first revision */
    uint16_t chunk_hdr_sz;   /* 12 bytes for first revision */
    uint32_t blk_sz;         /* block size in bytes, must be a multiple of 4 */
    uint32_t total_blks;     /* total blocks in the non-sparse output image */
    uint32_t total_chunks;   /* total chunks in the sparse input image */
    uint32_t image_checksum; /* CRC32 checksum. */
};

#define CHUNK_TYPE_RAW 0xCAC1
#define CHUNK_TYPE_FILL 0xCAC2
#define CHUNK_TYPE_DONT_CARE 0xCAC3

struct chunk_header {
    uint16_t chunk_type; /* 0xCAC1 -> raw; 0xCAC2 -> fill; 0xCAC3 -> don't care */
    uint16_t reserved1;
    uint32_t chunk_sz; /* in blocks in output image */
    uint32_t total_sz; /* in bytes of chunk input file including chunk header and data */
};

SparseInfo::SparseInfo(const std::string& path, android::base::unique_fd fd)
    : path_(path), fd_(std::move(fd)) {}

std::unique_ptr<SparseInfo> SparseInfo::Open(const std::string& path) {
    android::base::unique_fd fd(open(path.c_str(), O_RDONLY));
    if (fd < 0) {
        PLOG(ERROR) << "Failed to open image: " << path;
        return nullptr;
    }

    auto info = std::unique_ptr<SparseInfo>(new SparseInfo(path, std::move(fd)));

    uint32_t magic;
    if (android::base::ReadFully(info->fd_, &magic, sizeof(magic))) {
        if (lseek(info->fd_.get(), 0, SEEK_SET) < 0) {
            PLOG(ERROR) << "Failed to seek back to start in " << path;
            return nullptr;
        }
        if (magic == SPARSE_HEADER_MAGIC) {
            if (!info->ParseSparse()) {
                return nullptr;
            }
        } else {
            if (!info->ParseRaw()) {
                return nullptr;
            }
        }
    } else {
        PLOG(ERROR) << "Failed to read magic from " << path;
        return nullptr;
    }
    return info;
}

bool SparseInfo::ParseRaw() {
    struct stat st;
    if (fstat(fd_.get(), &st) < 0) {
        PLOG(ERROR) << "Failed to stat raw image " << path_;
        return false;
    }

    block_size_ = 4096; // Default block size
    total_blocks_ = st.st_size / block_size_;

    Chunk c;
    c.type = CHUNK_TYPE_RAW;
    c.out_block_start = 0;
    c.block_count = total_blocks_;
    c.file_offset = 0;
    chunks_.push_back(c);

    return true;
}

bool SparseInfo::ParseSparse() {
    sparse_header header;
    if (!android::base::ReadFully(fd_, &header, sizeof(header))) {
        PLOG(ERROR) << "Failed to read sparse header from " << path_;
        return false;
    }

    if (header.magic != SPARSE_HEADER_MAGIC) {
        LOG(ERROR) << "Bad magic: " << std::hex << header.magic << " in " << path_;
        return false;
    }

    if (header.major_version != SPARSE_HEADER_MAJOR_VER) {
        LOG(ERROR) << "Unknown major version: " << header.major_version << " in " << path_;
        return false;
    }

    block_size_ = header.blk_sz;
    total_blocks_ = header.total_blks;

    if (lseek(fd_.get(), header.file_hdr_sz, SEEK_SET) < 0) {
        PLOG(ERROR) << "Failed to seek to first chunk in " << path_;
        return false;
    }

    uint32_t current_out_block = 0;
    uint64_t current_file_offset = header.file_hdr_sz;

    for (uint32_t i = 0; i < header.total_chunks; i++) {
        chunk_header chunk;
        if (!android::base::ReadFully(fd_, &chunk, sizeof(chunk))) {
            PLOG(ERROR) << "Failed to read chunk header " << i << " from " << path_;
            return false;
        }

        Chunk c;
        c.type = chunk.chunk_type;
        c.out_block_start = current_out_block;
        c.block_count = chunk.chunk_sz;

        current_file_offset += header.chunk_hdr_sz;

        if (c.type == CHUNK_TYPE_RAW) {
            c.file_offset = current_file_offset;
            current_file_offset += (uint64_t)chunk.chunk_sz * block_size_;
            if (lseek(fd_.get(), current_file_offset, SEEK_SET) < 0) {
                PLOG(ERROR) << "Failed to seek past raw data in " << path_;
                return false;
            }
        } else if (c.type == CHUNK_TYPE_FILL) {
            if (!android::base::ReadFully(fd_, &c.fill_val, sizeof(c.fill_val))) {
                PLOG(ERROR) << "Failed to read fill value from " << path_;
                return false;
            }
            current_file_offset += sizeof(c.fill_val);
            if (lseek(fd_.get(), current_file_offset, SEEK_SET) < 0) {
                 PLOG(ERROR) << "Failed to seek past fill value in " << path_;
                 return false;
            }
        } else if (c.type == CHUNK_TYPE_DONT_CARE) {
            // No data in file
        } else {
            LOG(ERROR) << "Unknown chunk type: " << std::hex << c.type << " in " << path_;
            return false;
        }

        chunks_.push_back(c);
        current_out_block += chunk.chunk_sz;
    }

    return true;
}

bool SparseInfo::ReadBlocks(uint64_t block_start, uint32_t block_count, void* buf) const {
    uint8_t* out = reinterpret_cast<uint8_t*>(buf);
    uint64_t current_block = block_start;
    uint32_t remaining_blocks = block_count;

    while (remaining_blocks > 0) {
        auto it = std::upper_bound(chunks_.begin(), chunks_.end(), current_block,
            [](uint64_t val, const Chunk& chunk) {
                return val < (uint64_t)chunk.out_block_start + chunk.block_count;
            });

        if (it == chunks_.end() || current_block < it->out_block_start) {
            uint32_t skip = (it == chunks_.end())
                                    ? remaining_blocks
                                    : (it->out_block_start - current_block);
            skip = std::min(skip, remaining_blocks);
            memset(out, 0, skip * block_size_);
            out += skip * block_size_;
            current_block += skip;
            remaining_blocks -= skip;
            continue;
        }

        const Chunk& chunk = *it;
        uint32_t offset_in_chunk_blocks = current_block - chunk.out_block_start;
        uint32_t blocks_to_read =
                std::min(remaining_blocks, chunk.block_count - offset_in_chunk_blocks);

        if (chunk.type == CHUNK_TYPE_RAW) {
            uint64_t file_offset =
                    chunk.file_offset + (uint64_t)offset_in_chunk_blocks * block_size_;
            if (!android::base::ReadFullyAtOffset(fd_, out, blocks_to_read * block_size_,
                                                  file_offset)) {
                PLOG(ERROR) << "Failed to read raw data at offset " << file_offset
                            << " from " << path_;
                return false;
            }
        } else if (chunk.type == CHUNK_TYPE_FILL) {
            uint32_t fill_val = chunk.fill_val;
            for (uint32_t i = 0; i < blocks_to_read * block_size_; i += 4) {
                *reinterpret_cast<uint32_t*>(out + i) = fill_val;
            }
        } else if (chunk.type == CHUNK_TYPE_DONT_CARE) {
            memset(out, 0, blocks_to_read * block_size_);
        }

        out += blocks_to_read * block_size_;
        current_block += blocks_to_read;
        remaining_blocks -= blocks_to_read;
    }
    return true;
}

uint64_t SparseInfo::GetLogicalSize() const {
    return total_blocks_ * block_size_;
}

uint32_t SparseInfo::GetBlockSize() const {
    return block_size_;
}

}  // namespace snapshot
}  // namespace android
