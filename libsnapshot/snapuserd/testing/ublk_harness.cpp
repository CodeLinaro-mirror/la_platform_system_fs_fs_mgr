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

#include "ublk_harness.h"

#include <unistd.h>
#include <android-base/logging.h>
#include <libdm/dm.h>

namespace android {
namespace snapshot {

UblkDevice::UblkDevice(const std::string& name, std::shared_ptr<UblkBlockServerFactory> factory)
    : name_(name), factory_(factory) {}

const std::string& UblkDevice::GetPath() {
    if (path_.empty()) {
        auto dev_name = factory_->GetDeviceName(name_);
        if (dev_name) {
            path_ = *dev_name;
        }
    }
    return path_;
}

bool UblkDevice::Destroy() {
    auto& dm = android::dm::DeviceMapper::Instance();
    if (!dm.DeleteDeviceIfExists(name_)) {
        LOG(WARNING) << "Failed to delete dm-linear device " << name_;
    }
    return factory_->StopDevice(name_);
}

UblkTestHarness::UblkTestHarness() {
    block_server_factory_ = std::make_shared<UblkBlockServerFactory>();
    has_ublk_support_ = (access("/dev/ublk-control", F_OK) == 0);
}

std::unique_ptr<IUserDevice> UblkTestHarness::CreateUserDevice(const std::string& /*dev_name*/,
                                                              const std::string& misc_name,
                                                              uint64_t num_sectors) {
    if (!has_ublk_support_) {
        LOG(ERROR) << "ublk is not supported on this device";
        return nullptr;
    }
    // 1 queue is enough for testing
    if (!block_server_factory_->CreateDevice(misc_name, num_sectors, 1)) {
        LOG(ERROR) << "Failed to create ublk device " << misc_name;
        return nullptr;
    }
    return std::make_unique<UblkDevice>(misc_name, block_server_factory_);
}

IBlockServerFactory* UblkTestHarness::GetBlockServerFactory() {
    return block_server_factory_.get();
}

bool UblkTestHarness::HasUserDevice() {
    return has_ublk_support_;
}

}  // namespace snapshot
}  // namespace android
