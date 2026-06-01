// Copyright (C) 2023 The Android Open Source Project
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

#include <algorithm>
#include <flat_map>
#include <initializer_list>
#include <numeric>
#include <ranges>
#include <string_view>
#include <vector>

namespace android {
namespace snapshot {

template <typename Key, typename Value>
[[nodiscard]] std::flat_map<Key, Value> BuildAndDedupFlatMapInputs(std::vector<Key>& keys,
                                                                   std::vector<Value>& values) {
    std::vector<size_t> indices(keys.size());
    std::iota(indices.begin(), indices.end(), 0);
    auto zv = std::ranges::views::zip(keys, values, indices);
    std::ranges::sort(zv, [](const auto& a, const auto& b) {
        if (std::get<0>(a) != std::get<0>(b)) {
            return std::get<0>(a) < std::get<0>(b);
        }
        return std::get<2>(a) > std::get<2>(b);
    });

    auto dup_start = std::ranges::unique(zv, [](const auto& a, const auto& b) {
                         return std::get<0>(a) == std::get<0>(b);
                     }).begin();
    auto dist = std::ranges::distance(zv.begin(), dup_start);
    keys.erase(keys.begin() + dist, keys.end());
    values.erase(values.begin() + dist, values.end());

    keys.shrink_to_fit();
    values.shrink_to_fit();
    std::flat_map<Key, Value> result;
    result.replace(std::move(keys), std::move(values));
    return result;
}

bool SetThreadPriority(int priority);
bool SetProfiles(std::initializer_list<std::string_view> profiles);
bool KernelSupportsIoUring();
bool KernelSupportsDeferTask();

bool KernelSupportsCompressedSnapshots();

bool InitializeUringForMerge(struct io_uring* ring, int queue_depth);

int AdjustWorkerCountForCpu(int configured_workers, long num_cpus);

}  // namespace snapshot
}  // namespace android
