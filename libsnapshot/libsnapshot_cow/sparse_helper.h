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

#pragma once

#include <string>
#include <vector>
#include <memory>
#include <android-base/unique_fd.h>

namespace android {
namespace snapshot {

class SparseInfo {
public:
    struct Chunk {
        uint16_t type;
        uint32_t out_block_start;
        uint32_t block_count;
        uint64_t file_offset; // offset in sparse file (only for RAW)
        uint32_t fill_val;    // 32-bit fill value (only for FILL)
    };

    static std::unique_ptr<SparseInfo> Open(const std::string& path);

    // Read blocks into buffer. Handles translation. Thread-safe.
    bool ReadBlocks(uint64_t block_start, uint32_t block_count, void* buf) const;

    uint64_t GetLogicalSize() const;
    uint32_t GetBlockSize() const;

private:
    SparseInfo(const std::string& path, android::base::unique_fd fd);
    bool ParseSparse();
    bool ParseRaw();

    std::string path_;
    android::base::unique_fd fd_;
    uint32_t block_size_ = 0;
    uint64_t total_blocks_ = 0;
    std::vector<Chunk> chunks_;
};

}  // namespace snapshot
}  // namespace android
