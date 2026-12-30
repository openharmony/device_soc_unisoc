/*
 * Copyright (c) 2021-2023 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Drop-in replacement for the original hdi_device_interface.cpp.
 * Uses redisp (/dev/redisp0) exclusively -- no DRM
 * dependency.  No drm_*.h or libdrm headers are needed.
 *
 * To use: replace the original file in display_composer_vendor sources
 * with this one, and add the redisp_*.cpp files to the build.
 * All drm_*.cpp, hdi_drm_*.cpp, and hdi_gfx_composition.cpp can be
 * removed from the source list.  The libdrm dependency can also be
 * removed.
 */

#include "hdi_device_interface.h"
#include <vector>
#include "display_log.h"
#include "redisp_device.h"
#include "hdf_log.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {
std::vector<std::shared_ptr<HdiDeviceInterface>> HdiDeviceInterface::DiscoveryDevice()
{
    HDF_LOGI("enter");
    std::vector<std::shared_ptr<HdiDeviceInterface>> devices;

    std::shared_ptr<HdiDeviceInterface> redispDevice = RedispDevice::Create();
    if (!redispDevice) {
        HDF_LOGE("cannot create redisp device");
        return devices;
    }
    int ret = redispDevice->Init();
    if (ret == DISPLAY_SUCCESS) {
        HDF_LOGI("redisp device init success");
        devices.push_back(std::move(redispDevice));
    } else {
        HDF_LOGE("redisp device init failed, ret=%d", ret);
    }
    HDF_LOGI("exit, devices=%zu", devices.size());
    return devices;
}
}
}
}
