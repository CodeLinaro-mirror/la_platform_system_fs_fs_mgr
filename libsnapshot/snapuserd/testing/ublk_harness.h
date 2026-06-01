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

#include "harness.h"
#include <snapuserd/ublk_block_server.h>

namespace android {
namespace snapshot {

class UblkDevice final : public IUserDevice {
  public:
    UblkDevice(const std::string& name, std::shared_ptr<UblkBlockServerFactory> factory);
    const std::string& GetPath() override;
    bool Destroy() override;

  private:
    std::string name_;
    std::shared_ptr<UblkBlockServerFactory> factory_;
    std::string path_;
};

class UblkTestHarness final : public ITestHarness {
  public:
    UblkTestHarness();

    std::unique_ptr<IUserDevice> CreateUserDevice(const std::string& dev_name,
                                                  const std::string& misc_name,
                                                  uint64_t num_sectors) override;
    IBlockServerFactory* GetBlockServerFactory() override;
    bool HasUserDevice() override;

  private:
    std::shared_ptr<UblkBlockServerFactory> block_server_factory_;
    bool has_ublk_support_ = false;
};

}  // namespace snapshot
}  // namespace android
