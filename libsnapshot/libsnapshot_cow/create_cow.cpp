#include <linux/types.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <condition_variable>
#include <cstring>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <android-base/chrono_utils.h>
#include <android-base/file.h>
#include <android-base/hex.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/scopeguard.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>
#include <android/snapshot/snapshot.pb.h>
#include <ext4_utils/ext4_utils.h>
#include <fs_avb/fs_avb_util.h>
#include <gflags/gflags.h>
#include <libsnapshot/cow_writer.h>
#include "sparse_helper.h"
#include <fstream>
#include <libavb/libavb.h>
#include <openssl/sha.h>
#include <storage_literals/storage_literals.h>

DEFINE_string(source, "", "Source partition image");
DEFINE_string(target, "", "Target partition image");
DEFINE_uint64(partition_size, 0,
              "Size of the target partition in bytes. Used when source and target images are not "
              "available.");
DEFINE_string(
        output_dir, "",
        "Output directory to write the patch file to. Defaults to current working directory if "
        "not set.");
DEFINE_string(output_file, "", "Output file name for the patch. Overrides --output_dir.");
DEFINE_string(compression, "lz4",
              "Compression algorithm. Default is set to lz4. Available options: lz4, zstd, gz");
DEFINE_bool(merkel_tree, false, "If true, source image hash is obtained from verity merkel tree");
DEFINE_bool(inplace_copy_ops, false, "If true, inplace copy ops are added to the snapshot patch");
DEFINE_string(extract_verity, "",
              "Extract verity merkle tree to the specified file. Requires --source.");
DEFINE_bool(target_merkle_tree, false,
            "If true, target image hash is obtained from verity merkle tree");
DEFINE_string(dump_replace_blocks, "",
              "Dump REPLACE block indices to file when using --target_merkle_tree");
DEFINE_string(extract_replace_blocks, "",
              "Extract REPLACE blocks from --source into packed binary image using "
              "--replace_block_list");
DEFINE_string(replace_block_list, "",
              "Input text file containing block indices to extract for --extract_replace_blocks");
DEFINE_string(replace_blocks_data, "",
              "Packed binary file containing REPLACE block data when using --target_merkle_tree");

namespace android {
namespace snapshot {

static std::unique_ptr<android::fs_mgr::FsAvbHashtreeDescriptor> GetHashtreeDescriptorFromImage(
        const SparseInfo& info, const std::string& partition_name);

using namespace android::storage_literals;
using namespace android;
using android::base::unique_fd;

using android::snapshot::CreateCowWriter;
using android::snapshot::ICowWriter;

class CreateSnapshot {
  public:
    CreateSnapshot(const std::string& src_file, const std::string& target_file,
                   uint64_t partition_size, const std::string& patch_file,
                   const std::string& compression, const bool& merkel_tree,
                   const bool& inplace_copy_ops, const bool& target_merkle_tree = false,
                   const std::string& dump_replace_blocks = "",
                   const std::string& replace_blocks_data = "");
    bool CreateSnapshotPatch();

  private:
    /* source.img */
    std::string src_file_;
    /* target.img */
    std::string target_file_;
    /* size of target partition when source/target images are not available */
    uint64_t partition_size_ = 0;
    /* snapshot-patch generated */
    std::string patch_file_;

    /*
     * Active file which is being parsed by this instance.
     * It will either be source.img or target.img.
     */
    std::string parsing_file_;
    bool create_snapshot_patch_ = false;
    bool incremental_ = true;

    const int kNumThreads = 6;
    const size_t kBlockSizeToRead = 1_MiB;
    const size_t compression_factor_ = 64_KiB;
    size_t replace_ops_ = 0, copy_ops_ = 0, zero_ops_ = 0, in_place_ops_ = 0;

    std::unordered_map<std::string, int> source_block_hash_;
    std::mutex source_block_hash_lock_;

    std::unique_ptr<ICowWriter> writer_;
    std::mutex write_lock_;

    std::unique_ptr<uint8_t[]> zblock_;

    std::string compression_ = "lz4";
    unique_fd cow_fd_;

    std::vector<uint64_t> zero_blocks_;
    std::vector<uint64_t> replace_blocks_;
    std::unordered_map<uint64_t, uint64_t> copy_blocks_;

    const int BLOCK_SZ = 4_KiB;
    void SHA256(const void* data, size_t length, uint8_t out[32]);
    bool IsBlockAligned(uint64_t read_size) { return ((read_size & (BLOCK_SZ - 1)) == 0); }
    bool ReadBlocks(off_t offset, const int skip_blocks, const uint64_t dev_sz);
    std::string ToHexString(const uint8_t* buf, size_t len);

    bool CreateNoOpSnapshot();
    bool CreateSnapshotFullOta();
    bool CreateSnapshotFile();
    bool FindSourceBlockHash();
    bool PrepareParse(std::string& parsing_file, const bool createSnapshot);
    bool ParsePartition();
    void PrepareMergeBlock(const void* buffer, uint64_t block, std::string& block_hash);
    bool WriteV3Snapshots();
    size_t PrepareWrite(size_t* pending_ops, size_t start_index);

    bool CreateSnapshotWriter();
    bool WriteOrderedSnapshots();
    bool WriteNonOrderedSnapshots();
    bool VerifyMergeOrder();

    bool CalculateDigest(const void* buffer, size_t size, const void* salt, uint32_t salt_length,
                         uint8_t* digest);
    bool ParseSourceMerkelTree();
    bool ParseSourceForTargetMerkleTree();
    bool ParseTargetMerkleTree();
    bool CreateSnapshotFromTargetMerkleTree();

    bool use_merkel_tree_ = false;
    bool allow_inplace_copy_ops_ = false;
    bool target_merkle_tree_ = false;
    std::string dump_replace_blocks_;
    std::string replace_blocks_data_;
    uint64_t target_logical_size_ = 0;
    std::unique_ptr<SparseInfo> replace_info_;
    std::vector<uint8_t> target_salt_;
    std::vector<uint8_t> source_salt_;
    std::unique_ptr<SparseInfo> target_info_;
    std::unique_ptr<SparseInfo> source_info_;
};

void CreateSnapshotLogger(android::base::LogId, android::base::LogSeverity severity, const char*,
                          const char*, unsigned int, const char* message) {
    if (severity == android::base::ERROR) {
        fprintf(stderr, "%s\n", message);
    } else {
        fprintf(stdout, "%s\n", message);
    }
}

CreateSnapshot::CreateSnapshot(const std::string& src_file, const std::string& target_file,
                               uint64_t partition_size, const std::string& patch_file,
                               const std::string& compression, const bool& merkel_tree,
                               const bool& inplace_copy_ops, const bool& target_merkle_tree,
                               const std::string& dump_replace_blocks,
                               const std::string& replace_blocks_data)
    : src_file_(src_file),
      target_file_(target_file),
      partition_size_(partition_size),
      patch_file_(patch_file),
      use_merkel_tree_(merkel_tree),
      allow_inplace_copy_ops_(inplace_copy_ops),
      target_merkle_tree_(target_merkle_tree),
      dump_replace_blocks_(dump_replace_blocks),
      replace_blocks_data_(replace_blocks_data) {
    if (!compression.empty()) {
        compression_ = compression;
    }

    if (src_file_.empty()) {
        incremental_ = false;
    }

    if (!target_file_.empty() && !target_merkle_tree_) {
        target_info_ = SparseInfo::Open(target_file_);
    }
    if (!src_file_.empty() && !use_merkel_tree_) {
        source_info_ = SparseInfo::Open(src_file_);
    }
    zblock_ = std::make_unique<uint8_t[]>(BLOCK_SZ);
    std::memset(zblock_.get(), 0, BLOCK_SZ);
}

bool CreateSnapshot::PrepareParse(std::string& parsing_file, const bool createSnapshot) {
    parsing_file_ = parsing_file;
    create_snapshot_patch_ = createSnapshot;

    if (createSnapshot) {
        cow_fd_.reset(open(patch_file_.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666));
        if (cow_fd_ < 0) {
            PLOG(ERROR) << "Failed to open the snapshot-patch file: " << patch_file_;
            return false;
        }

        zblock_ = std::make_unique<uint8_t[]>(BLOCK_SZ);
        std::memset(zblock_.get(), 0, BLOCK_SZ);
    }
    return true;
}

/*
 * Create per-block sha256 hash of source partition
 */
bool CreateSnapshot::FindSourceBlockHash() {
    if (!PrepareParse(src_file_, false)) {
        return false;
    }

    if (use_merkel_tree_) {
        return ParseSourceMerkelTree();
    } else {
        return ParsePartition();
    }
}

bool CreateSnapshot::CalculateDigest(const void* buffer, size_t size, const void* salt,
                                     uint32_t salt_length, uint8_t* digest) {
    SHA256_CTX ctx;
    if (SHA256_Init(&ctx) != 1) {
        return false;
    }
    if (SHA256_Update(&ctx, salt, salt_length) != 1) {
        return false;
    }
    if (SHA256_Update(&ctx, buffer, size) != 1) {
        return false;
    }
    if (SHA256_Final(digest, &ctx) != 1) {
        return false;
    }
    return true;
}

bool CreateSnapshot::ParseSourceMerkelTree() {
    std::string fname = android::base::Basename(target_file_.c_str());
    std::string partitionName = fname.substr(0, fname.find(".img"));

    auto descriptor = GetHashtreeDescriptorFromImage(*target_info_, partitionName);
    if (descriptor == nullptr) {
        return false;
    }

    std::fstream input(src_file_, std::ios::in | std::ios::binary);
    VerityHash hash;
    if (!hash.ParseFromIstream(&input)) {
        LOG(ERROR) << "Failed to parse message.";
        return false;
    }

    std::string source_salt = hash.salt();
    source_salt.erase(std::remove(source_salt.begin(), source_salt.end(), '\0'), source_salt.end());
    if (!android::base::HexToBytes(source_salt, &source_salt_)) {
        LOG(ERROR) << "HexToBytes conversion failed for source salt: " << source_salt;
        return false;
    }

    std::string target_salt = descriptor->salt;
    if (!android::base::HexToBytes(target_salt, &target_salt_)) {
        LOG(ERROR) << "HexToBytes conversion failed for target salt: " << target_salt;
        return false;
    }

    std::vector<uint8_t> digest(32, 0);
    for (int i = 0; i < hash.block_hash_size(); i++) {
        CalculateDigest(hash.block_hash(i).data(), hash.block_hash(i).size(), target_salt_.data(),
                        target_salt_.size(), digest.data());
        source_block_hash_[ToHexString(digest.data(), 32)] = i;
    }

    return true;
}

bool CreateSnapshot::ParseSourceForTargetMerkleTree() {
    std::string fname = android::base::Basename(src_file_.c_str());
    std::string partitionName = fname.substr(0, fname.find(".img"));
    auto descriptor = GetHashtreeDescriptorFromImage(*source_info_, partitionName);
    if (descriptor != nullptr) {
        std::string source_salt = descriptor->salt;
        if (!android::base::HexToBytes(source_salt, &source_salt_)) {
            LOG(ERROR) << "HexToBytes conversion failed for source salt: " << source_salt;
            return false;
        }
    } else {
        source_salt_.clear();
    }

    std::fstream input(target_file_, std::ios::in | std::ios::binary);
    VerityHash hash;
    if (!hash.ParseFromIstream(&input)) {
        LOG(ERROR) << "Failed to parse message from target merkle tree: " << target_file_;
        return false;
    }
    std::string target_salt = hash.salt();
    target_salt.erase(std::remove(target_salt.begin(), target_salt.end(), '\0'), target_salt.end());
    if (!android::base::HexToBytes(target_salt, &target_salt_)) {
        LOG(ERROR) << "HexToBytes conversion failed for target salt: " << target_salt;
        return false;
    }

    return ParsePartition();
}

bool CreateSnapshot::ParseTargetMerkleTree() {
    std::fstream input(target_file_, std::ios::in | std::ios::binary);
    VerityHash hash;
    if (!hash.ParseFromIstream(&input)) {
        LOG(ERROR) << "Failed to parse message from target merkle tree: " << target_file_;
        return false;
    }

    target_logical_size_ = (uint64_t)hash.block_hash_size() * BLOCK_SZ;

    std::vector<uint8_t> zero_digest(32, 0);
    CalculateDigest(zblock_.get(), BLOCK_SZ, target_salt_.data(), target_salt_.size(),
                    zero_digest.data());
    std::string zero_hex = ToHexString(zero_digest.data(), zero_digest.size());

    for (int i = 0; i < hash.block_hash_size(); i++) {
        std::string target_hex = ToHexString(
                reinterpret_cast<const uint8_t*>(hash.block_hash(i).data()),
                hash.block_hash(i).size());

        if (target_hex == zero_hex) {
            zero_blocks_.push_back(i);
        } else {
            auto iter = source_block_hash_.find(target_hex);
            if (iter != source_block_hash_.end()) {
                if (allow_inplace_copy_ops_ || ((uint64_t)i != (uint64_t)iter->second)) {
                    copy_blocks_[i] = iter->second;
                } else {
                    in_place_ops_ += 1;
                }
            } else {
                replace_blocks_.push_back(i);
            }
        }
    }
    return true;
}

bool CreateSnapshot::CreateSnapshotFromTargetMerkleTree() {
    if (!PrepareParse(src_file_, false)) {
        return false;
    }
    if (!ParseSourceForTargetMerkleTree()) {
        return false;
    }
    if (!ParseTargetMerkleTree()) {
        return false;
    }

    if (!dump_replace_blocks_.empty()) {
        std::ofstream out(dump_replace_blocks_);
        if (!out.is_open()) {
            LOG(ERROR) << "Failed to open dump file: " << dump_replace_blocks_;
            return false;
        }
        for (uint64_t block : replace_blocks_) {
            out << block << "\n";
        }
        LOG(INFO) << "Dumped " << replace_blocks_.size() << " REPLACE block indices to "
                  << dump_replace_blocks_;
        return true;
    }

    if (patch_file_.empty()) {
        LOG(ERROR) << "--output_file is required to generate COW patch";
        return false;
    }
    if (replace_blocks_data_.empty()) {
        LOG(ERROR) << "--replace_blocks_data is required when generating COW patch with "
                      "--target_merkle_tree";
        return false;
    }

    replace_info_ = SparseInfo::Open(replace_blocks_data_);
    if (!replace_info_) {
        LOG(ERROR) << "Failed to open replace_blocks_data: " << replace_blocks_data_;
        return false;
    }

    cow_fd_.reset(open(patch_file_.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666));
    if (cow_fd_ < 0) {
        PLOG(ERROR) << "Failed to open snapshot-patch file: " << patch_file_;
        return false;
    }

    if (!WriteV3Snapshots()) {
        LOG(ERROR) << "Snapshot Write failed";
        return false;
    }
    return true;
}

/*
 * Create no-op snapshot patch, that is, a patch that leaves the target
 * partition intact.
 */
bool CreateSnapshot::CreateNoOpSnapshot() {
    if (!IsBlockAligned(partition_size_)) {
        LOG(ERROR) << "partition_size_: " << partition_size_ << " is not block aligned";
        return false;
    }

    cow_fd_.reset(open(patch_file_.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666));
    if (cow_fd_ < 0) {
        PLOG(ERROR) << "Failed to open the snapshot-patch file: " << patch_file_;
        return false;
    }

    if (!WriteV3Snapshots()) {
        LOG(ERROR) << "Snapshot Write failed";
        return false;
    }
    return true;
}

/*
 * Create snapshot file by comparing sha256 per block
 * of target.img with the constructed per-block sha256 hash
 * of source partition.
 */
bool CreateSnapshot::CreateSnapshotFile() {
    if (!PrepareParse(target_file_, true)) {
        return false;
    }
    return ParsePartition();
}

bool CreateSnapshot::CreateSnapshotFullOta() {
    if (!PrepareParse(target_file_, true)) {
        return false;
    }
    return ParsePartition();
}

/*
 * Creates snapshot patch file by comparing source.img and target.img
 */
bool CreateSnapshot::CreateSnapshotPatch() {
    if (!target_file_.empty() && !target_merkle_tree_ && !target_info_) {
        LOG(ERROR) << "Failed to open target image: " << target_file_;
        return false;
    }
    if (target_merkle_tree_) {
        if (target_file_.empty() || src_file_.empty() || !source_info_) {
            LOG(ERROR) << "Both --source (image) and --target (.pb) are required for "
                          "--target_merkle_tree";
            return false;
        }
        return CreateSnapshotFromTargetMerkleTree();
    }
    if (!src_file_.empty() && !use_merkel_tree_ && !source_info_) {
        LOG(ERROR) << "Failed to open source image: " << src_file_;
        return false;
    }

    if (partition_size_ > 0) {
        return CreateNoOpSnapshot();
    }
    if (!incremental_) {
        return CreateSnapshotFullOta();
    }

    if (!FindSourceBlockHash()) {
        return false;
    }
    return CreateSnapshotFile();
}

void CreateSnapshot::SHA256(const void* data, size_t length, uint8_t out[32]) {
    SHA256_CTX c;
    SHA256_Init(&c);
    SHA256_Update(&c, data, length);
    SHA256_Final(out, &c);
}

std::string CreateSnapshot::ToHexString(const uint8_t* buf, size_t len) {
    char lookup[] = "0123456789abcdef";
    std::string out(len * 2 + 1, '\0');
    char* outp = out.data();
    for (; len > 0; len--, buf++) {
        *outp++ = (char)lookup[*buf >> 4];
        *outp++ = (char)lookup[*buf & 0xf];
    }
    return out;
}

void CreateSnapshot::PrepareMergeBlock(const void* buffer, uint64_t block,
                                       std::string& block_hash) {
    if (incremental_) {
        if (std::memcmp(zblock_.get(), buffer, BLOCK_SZ) == 0) {
            std::lock_guard<std::mutex> lock(write_lock_);
            zero_blocks_.push_back(block);
            return;
        }

        auto iter = source_block_hash_.find(block_hash);
        if (iter != source_block_hash_.end()) {
            std::lock_guard<std::mutex> lock(write_lock_);
            // In-place copy is skipped conditionally
            if (allow_inplace_copy_ops_ || (block != iter->second)) {
                copy_blocks_[block] = iter->second;
            } else {
                in_place_ops_ += 1;
            }
            return;
        }
    }
    std::lock_guard<std::mutex> lock(write_lock_);
    replace_blocks_.push_back(block);
}

size_t CreateSnapshot::PrepareWrite(size_t* pending_ops, size_t start_index) {
    size_t num_ops = *pending_ops;
    uint64_t start_block = replace_blocks_[start_index];
    size_t nr_consecutive = 1;
    num_ops -= 1;
    while (num_ops) {
        uint64_t next_block = replace_blocks_[start_index + nr_consecutive];
        if (next_block != start_block + nr_consecutive) {
            break;
        }
        nr_consecutive += 1;
        num_ops -= 1;
    }
    return nr_consecutive;
}

bool CreateSnapshot::CreateSnapshotWriter() {
    uint64_t dev_sz = partition_size_;
    if (partition_size_ == 0) {
        if (target_info_) {
            dev_sz = target_info_->GetLogicalSize();
        } else if (target_logical_size_ > 0) {
            dev_sz = target_logical_size_;
        } else {
            LOG(ERROR) << "Could not determine target partition size";
            return false;
        }
    }
    CowOptions options;
    options.compression = compression_;
    options.num_compress_threads = 2;
    options.batch_write = true;
    options.cluster_ops = 600;
    options.compression_factor = compression_factor_;
    options.max_blocks = {dev_sz / options.block_size};
    writer_ = CreateCowWriter(3, options, std::move(cow_fd_));
    return true;
}

bool CreateSnapshot::WriteNonOrderedSnapshots() {
    zero_ops_ = zero_blocks_.size();
    for (auto it = zero_blocks_.begin(); it != zero_blocks_.end(); it++) {
        if (!writer_->AddZeroBlocks(*it, 1)) {
            return false;
        }
    }
    std::string buffer(compression_factor_, '\0');

    replace_ops_ = replace_blocks_.size();
    size_t blocks_to_compress = replace_blocks_.size();
    size_t num_ops = 0;
    size_t block_index = 0;
    while (blocks_to_compress) {
        num_ops = std::min((compression_factor_ / BLOCK_SZ), blocks_to_compress);
        auto linear_blocks = PrepareWrite(&num_ops, block_index);

        uint64_t block_start = replace_blocks_[block_index];
        const SparseInfo* info = target_info_.get();
        uint64_t read_start = block_start;
        if (target_merkle_tree_) {
            info = replace_info_.get();
            read_start = block_index;
        }
        if (!info || !info->ReadBlocks(read_start, linear_blocks, buffer.data())) {
            LOG(ERROR) << "Failed to read at block: " << block_start
                       << " size (blocks): " << linear_blocks;
            return false;
        }
        if (!writer_->AddRawBlocks(replace_blocks_[block_index], buffer.data(),
                                   linear_blocks * BLOCK_SZ)) {
            LOG(ERROR) << "AddRawBlocks failed";
            return false;
        }

        block_index += linear_blocks;
        blocks_to_compress -= linear_blocks;
    }
    if (!writer_->Finalize()) {
        return false;
    }
    return true;
}
bool CreateSnapshot::WriteOrderedSnapshots() {
    // Sort copy_blocks_ by target block index so consecutive
    // target blocks can be together
    std::vector<std::pair<uint64_t, uint64_t>> sorted_copy_blocks_(copy_blocks_.begin(),
                                                                   copy_blocks_.end());
    std::sort(sorted_copy_blocks_.begin(), sorted_copy_blocks_.end());
    std::unordered_map<uint64_t, std::vector<uint64_t>> dependency_graph;
    std::unordered_map<uint64_t, int> in_degree;

    // Initialize in-degree and build the dependency graph
    for (const auto& [target, source] : sorted_copy_blocks_) {
        in_degree[target] = 0;
        if (copy_blocks_.count(source)) {
            // this source block itself gets modified
            // Only add a dependency if it's not a self-loop causing it.
            // An X->X operation should not make X depend on itself in a way that forms a cycle.
            if (source != target) {
                dependency_graph[source].push_back(target);
                in_degree[target]++;
            }
        }
    }

    std::vector<uint64_t> ordered_copy_ops_;
    std::deque<uint64_t> queue;

    // Add nodes with in-degree 0 (no dependency) to the queue
    for (const auto& [target, degree] : in_degree) {
        if (degree == 0) {
            queue.push_back(target);
        }
    }

    while (!queue.empty()) {
        uint64_t current_target = queue.front();
        queue.pop_front();
        ordered_copy_ops_.push_back(current_target);

        if (dependency_graph.count(current_target)) {
            for (uint64_t neighbor : dependency_graph[current_target]) {
                in_degree[neighbor]--;
                if (in_degree[neighbor] == 0) {
                    queue.push_back(neighbor);
                }
            }
        }
    }

    // Detect cycles and change those blocks to replace blocks
    if (ordered_copy_ops_.size() != copy_blocks_.size()) {
        LOG(INFO) << "Cycle detected in copy operations! Converting some to replace.";
        std::unordered_set<uint64_t> safe_targets_(ordered_copy_ops_.begin(),
                                                   ordered_copy_ops_.end());
        for (auto it = copy_blocks_.begin(); it != copy_blocks_.end();) {
            if (safe_targets_.find(it->first) == safe_targets_.end()) {
                replace_blocks_.push_back(it->first);
                it = copy_blocks_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::reverse(ordered_copy_ops_.begin(), ordered_copy_ops_.end());
    // Add the copy blocks
    copy_ops_ = 0;
    for (uint64_t target : ordered_copy_ops_) {
        LOG(DEBUG) << "copy target: " << target << " source: " << copy_blocks_[target];
        if (!writer_->AddCopy(target, copy_blocks_[target], 1)) {
            return false;
        }
        copy_ops_++;
    }
    // Sort the blocks so that if the blocks are contiguous, it would help
    // compress multiple blocks in one shot based on the compression factor.
    std::sort(replace_blocks_.begin(), replace_blocks_.end());
    LOG(DEBUG) << "Total copy ops: " << copy_ops_;
    return true;
}

bool CreateSnapshot::VerifyMergeOrder() {
    unique_fd read_fd;
    read_fd.reset(open(patch_file_.c_str(), O_RDONLY));
    if (read_fd < 0) {
        PLOG(ERROR) << "Failed to open the snapshot-patch file: " << patch_file_;
        return false;
    }
    CowReader reader;
    if (!reader.Parse(read_fd)) {
        LOG(ERROR) << "Parse failed";
        return false;
    }

    if (!reader.VerifyMergeOps()) {
        LOG(ERROR) << "MergeOps Order is wrong";
        return false;
    }
    return true;
}

bool CreateSnapshot::WriteV3Snapshots() {
    if (!CreateSnapshotWriter()) {
        return false;
    }
    if (!WriteOrderedSnapshots()) {
        return false;
    }
    if (!WriteNonOrderedSnapshots()) {
        return false;
    }
    if (!VerifyMergeOrder()) {
        return false;
    }

    LOG(INFO) << "In-place: " << in_place_ops_ << " Zero: " << zero_ops_
              << " Replace: " << replace_ops_ << " copy: " << copy_ops_;
    return true;
}

bool CreateSnapshot::ReadBlocks(off_t offset, const int skip_blocks, const uint64_t dev_sz) {
    const SparseInfo* info = (parsing_file_ == src_file_) ? source_info_.get() : target_info_.get();
    if (!info) {
        LOG(ERROR) << "No SparseInfo for " << parsing_file_;
        return false;
    }

    loff_t file_offset = offset;
    const uint64_t read_sz = kBlockSizeToRead;
    std::unique_ptr<uint8_t[]> buffer = std::make_unique<uint8_t[]>(read_sz);
    std::vector<std::pair<std::string, uint64_t>> local_hash_list;

    while (true) {
        size_t to_read = std::min((dev_sz - file_offset), read_sz);

        if (!IsBlockAligned(to_read)) {
            to_read &= ~(BLOCK_SZ - 1);
        }
        if (!to_read) {
            break;
        }

        uint64_t block_index = file_offset / BLOCK_SZ;
        uint32_t blocks_to_read = to_read / BLOCK_SZ;

        if (!info->ReadBlocks(block_index, blocks_to_read, buffer.get())) {
            LOG(ERROR) << "Failed to read blocks at index: " << block_index
                       << " from " << parsing_file_;
            return false;
        }

        size_t num_blocks = to_read / BLOCK_SZ;
        uint64_t buffer_offset = 0;
        off_t foffset = file_offset;

        while (num_blocks) {
            const void* bufptr = (char*)buffer.get() + buffer_offset;
            uint64_t blkindex = foffset / BLOCK_SZ;
            std::string hash;

            if (target_merkle_tree_) {
                std::vector<uint8_t> digest(32, 0);
                CalculateDigest(bufptr, BLOCK_SZ, target_salt_.data(), target_salt_.size(),
                                digest.data());
                hash = ToHexString(digest.data(), digest.size());
            } else if (create_snapshot_patch_ && use_merkel_tree_) {
                std::vector<uint8_t> digest(32, 0);
                CalculateDigest(bufptr, BLOCK_SZ, source_salt_.data(), source_salt_.size(),
                                digest.data());
                std::vector<uint8_t> final_digest(32, 0);
                CalculateDigest(digest.data(), digest.size(), target_salt_.data(),
                                target_salt_.size(), final_digest.data());

                hash = ToHexString(final_digest.data(), final_digest.size());
            } else {
                uint8_t checksum[32];
                SHA256(bufptr, BLOCK_SZ, checksum);
                hash = ToHexString(checksum, sizeof(checksum));
            }

            if (create_snapshot_patch_) {
                PrepareMergeBlock(bufptr, blkindex, hash);
            } else {
                local_hash_list.emplace_back(std::move(hash), blkindex);
            }
            buffer_offset += BLOCK_SZ;
            foffset += BLOCK_SZ;
            num_blocks -= 1;
        }

        file_offset += (skip_blocks * to_read);
        if (file_offset >= dev_sz) {
            break;
        }
    }

    if (!create_snapshot_patch_ && !local_hash_list.empty()) {
        std::lock_guard<std::mutex> lock(source_block_hash_lock_);
        for (auto& [h, idx] : local_hash_list) {
            if (source_block_hash_.count(h) == 0) {
                source_block_hash_[h] = idx;
            }
        }
    }

    return true;
}

bool CreateSnapshot::ParsePartition() {
    const SparseInfo* info = (parsing_file_ == src_file_) ? source_info_.get() : target_info_.get();
    if (!info) {
        LOG(ERROR) << "No SparseInfo for " << parsing_file_;
        return false;
    }

    uint64_t dev_sz = info->GetLogicalSize();
    if (!dev_sz) {
        LOG(ERROR) << "Could not determine block device size: " << parsing_file_;
        return false;
    }

    if (!IsBlockAligned(dev_sz)) {
        LOG(ERROR) << "dev_sz: " << dev_sz << " is not block aligned";
        return false;
    }

    int num_threads = kNumThreads;

    std::vector<std::future<bool>> threads;
    off_t start_offset = 0;
    const int skip_blocks = num_threads;

    while (num_threads) {
        threads.emplace_back(std::async(std::launch::async, &CreateSnapshot::ReadBlocks, this,
                                        start_offset, skip_blocks, dev_sz));
        start_offset += kBlockSizeToRead;
        num_threads -= 1;
        if (start_offset >= dev_sz) {
            break;
        }
    }

    bool ret = true;
    for (auto& t : threads) {
        ret = t.get() && ret;
    }

    if (ret && create_snapshot_patch_ && !WriteV3Snapshots()) {
        LOG(ERROR) << "Snapshot Write failed";
        return false;
    }

    return ret;
}

static std::unique_ptr<android::fs_mgr::FsAvbHashtreeDescriptor> GetHashtreeDescriptorFromImage(
        const SparseInfo& info, const std::string& partition_name) {
    uint64_t logical_size = info.GetLogicalSize();
    uint32_t block_size = info.GetBlockSize();

    if (logical_size < block_size) {
        LOG(ERROR) << "Image size too small: " << logical_size;
        return nullptr;
    }

    uint64_t last_block_index = (logical_size / block_size) - 1;
    std::vector<uint8_t> last_block(block_size);
    if (!info.ReadBlocks(last_block_index, 1, last_block.data())) {
        LOG(ERROR) << "Failed to read last block of partition " << partition_name;
        return nullptr;
    }

    uint64_t footer_offset_in_block = block_size - AVB_FOOTER_SIZE;
    AvbFooter footer;
    memcpy(&footer, last_block.data() + footer_offset_in_block, AVB_FOOTER_SIZE);

    uint64_t vbmeta_offset = 0;
    uint64_t vbmeta_size = 0;

    if (memcmp(footer.magic, AVB_FOOTER_MAGIC, AVB_FOOTER_MAGIC_LEN) == 0) {
        vbmeta_offset = avb_be64toh(footer.vbmeta_offset);
        vbmeta_size = avb_be64toh(footer.vbmeta_size);
        LOG(INFO) << partition_name << ": Found AVB footer. vbmeta_offset: " << vbmeta_offset
                  << ", vbmeta_size: " << vbmeta_size;
    } else {
        LOG(INFO) << partition_name << ": No AVB footer found. Assuming vbmeta is at offset 0";
        vbmeta_offset = 0;

        std::vector<uint8_t> first_block(block_size);
        if (!info.ReadBlocks(0, 1, first_block.data())) {
            LOG(ERROR) << "Failed to read first block of partition " << partition_name;
            return nullptr;
        }

        AvbVBMetaImageHeader* vbmeta_header =
                reinterpret_cast<AvbVBMetaImageHeader*>(first_block.data());
        if (memcmp(vbmeta_header->magic, AVB_MAGIC, AVB_MAGIC_LEN) != 0) {
            LOG(ERROR) << partition_name << ": Bad vbmeta magic at offset 0";
            return nullptr;
        }

        vbmeta_size = sizeof(AvbVBMetaImageHeader) +
                      avb_be64toh(vbmeta_header->authentication_data_block_size) +
                      avb_be64toh(vbmeta_header->auxiliary_data_block_size);
        LOG(INFO) << partition_name << ": Calculated vbmeta_size from header: " << vbmeta_size;
    }

    if (vbmeta_size == 0 || vbmeta_size > android::fs_mgr::VBMetaData::kMaxVBMetaSize) {
        LOG(ERROR) << partition_name << ": Invalid vbmeta size: " << vbmeta_size;
        return nullptr;
    }

    uint64_t vbmeta_start_block = vbmeta_offset / block_size;
    uint64_t vbmeta_end_block = (vbmeta_offset + vbmeta_size + block_size - 1) / block_size;
    uint32_t num_blocks = vbmeta_end_block - vbmeta_start_block;

    std::vector<uint8_t> vbmeta_blocks(num_blocks * block_size);
    if (!info.ReadBlocks(vbmeta_start_block, num_blocks, vbmeta_blocks.data())) {
         LOG(ERROR) << partition_name << ": Failed to read vbmeta blocks";
         return nullptr;
    }

    uint64_t offset_in_first_block = vbmeta_offset % block_size;
    uint8_t* vbmeta_data = vbmeta_blocks.data() + offset_in_first_block;

    android::fs_mgr::VBMetaData vbmeta(vbmeta_data, vbmeta_size, partition_name);
    std::string real_partition_name = partition_name;
    auto partition_names = android::fs_mgr::GetAllPartitionNames(vbmeta);
    if (std::find(partition_names.begin(), partition_names.end(), partition_name) ==
        partition_names.end()) {
        if (!partition_names.empty()) {
            if (partition_names.size() == 1) {
                real_partition_name = partition_names[0];
                LOG(INFO) << "Partition " << partition_name
                          << " not found in vbmeta, using " << real_partition_name;
            } else {
                for (const auto& name : partition_names) {
                    if (partition_name.find(name) == 0 || name.find(partition_name) == 0) {
                        real_partition_name = name;
                        LOG(INFO) << "Partition " << partition_name
                                  << " not found in vbmeta, matched to " << real_partition_name;
                        break;
                    }
                }
            }
        }
    }

    auto descriptor =
            android::fs_mgr::GetHashtreeDescriptor(real_partition_name, std::move(vbmeta));
    if (descriptor == nullptr) {
        LOG(ERROR) << real_partition_name << ": Hashtree descriptor not found in vbmeta";
        return nullptr;
    }

    return descriptor;
}

static bool CalculateDigestForVerity(const void* buffer, size_t size, const void* salt,
                                     uint32_t salt_length, uint8_t* digest) {
    SHA256_CTX ctx;
    if (SHA256_Init(&ctx) != 1) {
        return false;
    }
    if (SHA256_Update(&ctx, salt, salt_length) != 1) {
        return false;
    }
    if (SHA256_Update(&ctx, buffer, size) != 1) {
        return false;
    }
    if (SHA256_Final(digest, &ctx) != 1) {
        return false;
    }
    return true;
}

static bool GetBlockHashFromMerkelTree(const SparseInfo& info, uint64_t image_size,
                                       uint32_t data_block_size, uint32_t hash_block_size,
                                       uint64_t tree_offset,
                                       std::vector<std::string>& out_block_hash) {
    uint32_t padded_digest_size = 32;
    if (image_size % data_block_size != 0) {
        LOG(ERROR) << "Image_size: " << image_size
                   << " not a multiple of data block size: " << data_block_size;
        return false;
    }

    std::vector<std::pair<uint64_t, uint64_t>> levels;
    uint64_t data_block_count = image_size / data_block_size;
    uint32_t digests_per_block = hash_block_size / padded_digest_size;
    uint32_t level_block_count = data_block_count;
    while (level_block_count > 1) {
        uint32_t next_level_block_count =
                (level_block_count + digests_per_block - 1) / digests_per_block;
        levels.emplace_back(std::make_pair(next_level_block_count * hash_block_size, 0));
        level_block_count = next_level_block_count;
    }
    levels.emplace_back(std::make_pair(0, 0));
    for (auto level = std::prev(levels.end()); level != levels.begin(); level--) {
        std::prev(level)->second = level->second + level->first;
    }

    auto level = levels.begin();
    std::string hash_block(hash_block_size, '\0');
    uint64_t block_offset = tree_offset + level->second;
    uint64_t t_read_blocks = 0;
    uint64_t blockidx = 0;
    uint64_t num_hash_blocks = level->first / hash_block_size;
    while ((t_read_blocks < num_hash_blocks) && (blockidx < data_block_count)) {
        uint64_t block_index = block_offset / info.GetBlockSize();
        uint32_t blocks_to_read = hash_block_size / info.GetBlockSize();
        if (!info.ReadBlocks(block_index, blocks_to_read, hash_block.data())) {
            LOG(ERROR) << "Failed to read tree block at index: " << block_index;
            return false;
        }

        for (uint32_t offset = 0; offset < hash_block.size(); offset += padded_digest_size) {
            std::string single_hash = hash_block.substr(offset, padded_digest_size);
            out_block_hash.emplace_back(single_hash);

            blockidx += 1;
            if (blockidx >= data_block_count) {
                break;
            }
        }

        block_offset += hash_block_size;
        t_read_blocks += 1;
    }
    return true;
}

bool ExtractVerityHash(const std::string& image_path, const std::string& output_path) {
    std::string fname = android::base::Basename(image_path.c_str());
    std::string partition_name = fname.substr(0, fname.find(".img"));

    auto info = SparseInfo::Open(image_path);
    if (!info) {
        LOG(ERROR) << "Failed to open image: " << image_path;
        return false;
    }

    auto descriptor = GetHashtreeDescriptorFromImage(*info, partition_name);
    if (descriptor == nullptr) {
        return false;
    }

    std::vector<std::string> block_hash;
    if (!GetBlockHashFromMerkelTree(*info, descriptor->image_size, descriptor->data_block_size,
                                    descriptor->hash_block_size, descriptor->tree_offset,
                                    block_hash)) {
        LOG(ERROR) << "GetBlockHashFromMerkelTree failed";
        return false;
    }

    uint64_t dev_sz = info->GetLogicalSize();
    uint64_t fec_size = dev_sz - descriptor->image_size;
    if (fec_size % descriptor->data_block_size != 0) {
        LOG(ERROR) << "fec_size isn't multiple of data block size";
        return false;
    }

    std::vector<uint8_t> salt;
    const std::string& salt_str = descriptor->salt;
    if (!android::base::HexToBytes(salt_str, &salt)) {
        LOG(ERROR) << "HexToBytes conversion failed for salt";
        return false;
    }

    uint64_t file_offset = descriptor->image_size;
    std::vector<uint8_t> hash_block(descriptor->hash_block_size, 0);
    while (file_offset < dev_sz) {
        uint64_t block_index = file_offset / info->GetBlockSize();
        uint32_t blocks_to_read = descriptor->hash_block_size / info->GetBlockSize();
        if (!info->ReadBlocks(block_index, blocks_to_read, hash_block.data())) {
            LOG(ERROR) << "Failed to read tree block at index: " << block_index;
            return false;
        }
        std::string digest(32, '\0');
        CalculateDigestForVerity(hash_block.data(), descriptor->hash_block_size, salt.data(),
                                 salt.size(), reinterpret_cast<uint8_t*>(digest.data()));
        block_hash.push_back(digest);
        file_offset += descriptor->hash_block_size;
    }

    VerityHash verity_hash;
    verity_hash.set_partition_name(partition_name);
    verity_hash.set_salt(salt_str);
    for (const auto& hash : block_hash) {
        verity_hash.add_block_hash(hash.data(), hash.size());
    }

    std::string content;
    if (!verity_hash.SerializeToString(&content)) {
        LOG(ERROR) << "Unable to serialize verity_hash";
        return false;
    }
    if (!android::base::WriteStringToFile(content, output_path)) {
        PLOG(ERROR) << "Unable to write VerityHash to " << output_path;
        return false;
    }

    LOG(INFO) << "Successfully extracted verity hash to " << output_path
              << " (blocks: " << block_hash.size() << ")";
    return true;
}

bool ExtractReplaceBlocks(const std::string& image_path, const std::string& block_list_path,
                          const std::string& output_path) {
    auto info = SparseInfo::Open(image_path);
    if (!info) {
        LOG(ERROR) << "Failed to open image: " << image_path;
        return false;
    }

    std::ifstream list_file(block_list_path);
    if (!list_file.is_open()) {
        LOG(ERROR) << "Failed to open replace block list: " << block_list_path;
        return false;
    }

    android::base::unique_fd out_fd(open(output_path.c_str(),
                                         O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666));
    if (out_fd < 0) {
        PLOG(ERROR) << "Failed to open output file: " << output_path;
        return false;
    }

    uint32_t block_size = info->GetBlockSize();
    std::vector<uint8_t> buffer(block_size);
    std::string line;
    uint64_t total_extracted = 0;

    while (std::getline(list_file, line)) {
        if (line.empty()) continue;
        uint64_t block_index = 0;
        if (!android::base::ParseUint(line, &block_index)) {
            LOG(ERROR) << "Invalid block index in block list: " << line;
            return false;
        }

        if (!info->ReadBlocks(block_index, 1, buffer.data())) {
            LOG(ERROR) << "Failed to read block " << block_index << " from " << image_path;
            return false;
        }

        if (!android::base::WriteFully(out_fd, buffer.data(), block_size)) {
            PLOG(ERROR) << "Failed to write extracted block " << block_index << " to "
                        << output_path;
            return false;
        }
        total_extracted++;
    }

    LOG(INFO) << "Successfully extracted " << total_extracted << " REPLACE blocks to "
              << output_path;
    return true;
}

}  // namespace snapshot
}  // namespace android

constexpr char kUsage[] = R"(
NAME
    create_snapshot - Create snapshot patches

SYNOPSIS
    $create_snapshot --source=<source.img> --target=<target.img> --compression="<compression-algorithm"

    source.img -> Source partition image
    target.img -> Target partition image
    partition_size -> Size of the target partition in bytes. Used when source and target images are not available.
                      Cannot be used with --source and --target. Creates a "no-op" patch that leaves the target
                      partition intact.
    compression -> compression algorithm. Default set to lz4. Supported types are gz, lz4, zstd.
    merkel_tree -> If true, source image hash is obtained from verity merkel tree.
    inplace_copy_ops -> If true, inplace copy ops are added to the snapshot patch.
    output_dir -> Output directory to write the patch file to. Defaults to current working directory if not set.
    output_file -> Output file name for the patch. Overrides --output_dir.

EXAMPLES

   $ create_snapshot $SOURCE_BUILD/system.img $TARGET_BUILD/system.img
   $ create_snapshot $SOURCE_BUILD/product.img $TARGET_BUILD/product.img --compression="zstd"
   $ create_snapshot $SOURCE_BUILD/product.img $TARGET_BUILD/product.img --merkel_tree --output_dir=/tmp/create_snapshot_output
   $ create_snapshot $SOURCE_BUILD/product.img $TARGET_BUILD/product.img --output_file=/tmp/my.patch
   $ create_snapshot $SOURCE_BUILD/product.img $TARGET_BUILD/product.img --inplace_copy_ops
   $ create_snapshot --partition_size=1048576 --output_file=/tmp/my.patch

)";

int main(int argc, char* argv[]) {
    android::base::InitLogging(argv, &android::snapshot::CreateSnapshotLogger);
    ::gflags::SetUsageMessage(kUsage);
    ::gflags::ParseCommandLineFlags(&argc, &argv, true);

    std::string source_file = FLAGS_source;
    std::string target_file = FLAGS_target;

    if (!FLAGS_extract_verity.empty()) {
        if (source_file.empty()) {
            LOG(ERROR) << "--source (image path) is required for --extract_verity";
            return 1;
        }
        if (!android::snapshot::ExtractVerityHash(source_file, FLAGS_extract_verity)) {
            LOG(ERROR) << "Failed to extract verity hash";
            return 1;
        }
        return 0;
    }

    if (!FLAGS_extract_replace_blocks.empty()) {
        if (source_file.empty() || FLAGS_replace_block_list.empty()) {
            LOG(ERROR) << "--source and --replace_block_list are required for "
                          "--extract_replace_blocks";
            return 1;
        }
        if (!android::snapshot::ExtractReplaceBlocks(source_file, FLAGS_replace_block_list,
                                                     FLAGS_extract_replace_blocks)) {
            LOG(ERROR) << "Failed to extract replace blocks";
            return 1;
        }
        return 0;
    }

    if (FLAGS_partition_size > 0) {
        // If --partition_size is specified, --source and --target must NOT be set.
        if (!source_file.empty() || !target_file.empty()) {
            LOG(INFO) << kUsage;
            return 1;
        }
    } else {
        // Otherwise, --target is required.
        if (target_file.empty()) {
            LOG(INFO) << kUsage;
            return 0;
        }
    }

    if (target_file.empty() && !source_file.empty()) {
        LOG(INFO) << kUsage;
        return 0;
    }

    std::string snapshotfile;
    if (!FLAGS_output_file.empty()) {
        snapshotfile = FLAGS_output_file;
    } else {
        std::string fname = android::base::Basename(FLAGS_target.c_str());
        auto parts = android::base::Split(fname, ".");
        snapshotfile = parts[0] + ".patch";
        if (!FLAGS_output_dir.empty()) {
            snapshotfile = FLAGS_output_dir + "/" + snapshotfile;
        }
    }
    android::snapshot::CreateSnapshot snapshot(
            source_file, target_file, FLAGS_partition_size, snapshotfile, FLAGS_compression,
            FLAGS_merkel_tree, FLAGS_inplace_copy_ops, FLAGS_target_merkle_tree,
            FLAGS_dump_replace_blocks, FLAGS_replace_blocks_data);

    if (!snapshot.CreateSnapshotPatch()) {
        LOG(ERROR) << "Snapshot creation failed";
        return -1;
    }

    if (!FLAGS_dump_replace_blocks.empty()) {
        LOG(INFO) << "REPLACE blocks dumped successfully to " << FLAGS_dump_replace_blocks;
    } else {
        LOG(INFO) << "Snapshot patch: " << snapshotfile << " created successfully";
    }
    return 0;
}
