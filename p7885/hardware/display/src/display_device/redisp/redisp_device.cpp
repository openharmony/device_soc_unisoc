/*
 * Copyright (c) 2024 Huawei Device Co., Ltd.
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

#include "redisp_device.h"
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#include <type_traits>
#include "display_log.h"
#include "redisp_display.h"
#include "redisp_vsync_worker.h"
#include "hdf_log.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

/* Screen 0 of the redisp node rule /dev/redisp<N> (single-screen product). */
static constexpr const char *REDISP_DEV_PATH = "/dev/redisp0";

int RedispDevice::sOwnerFd = -1;

static_assert(!std::is_abstract<RedispDevice>::value,
    "RedispDevice leaves a pure virtual of HdiDeviceInterface unimplemented");

RedispDevice::RedispDevice(int fd) : mFd(fd) {}

RedispDevice::~RedispDevice()
{
    DeInit();
}

std::shared_ptr<HdiDeviceInterface> RedispDevice::Create()
{
    if (sOwnerFd >= 0) {
        HDF_LOGE("%s is open as fd=%d by a live device, a second Create() is refused: DeInit() it first",
                 REDISP_DEV_PATH, sOwnerFd);
        return nullptr;
    }
    HDF_LOGI("opening %s", REDISP_DEV_PATH);
    int fd = open(REDISP_DEV_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        HDF_LOGE("open %s failed: %s (errno=%d)", REDISP_DEV_PATH, strerror(errno), errno);
        return nullptr;
    }
    sOwnerFd = fd;
    HDF_LOGI("open ok, fd=%d", fd);
    return std::make_shared<RedispDevice>(fd);
}

int RedispDevice::GetFd()
{
  DISPLAY_LOGI();
    return sOwnerFd;
}

int32_t RedispDevice::Init()
{
    HDF_LOGI("enter, mFd=%d", mFd);
    if (mFd < 0) {
        HDF_LOGE("redisp fd not open");
        return DISPLAY_FAILURE;
    }
    HDF_LOGI("init success");
    return DISPLAY_SUCCESS;
}

void RedispDevice::DeInit()
{
    if (mFd >= 0) {
        /*
         * The vsync worker's thread waits on this fd (RedispDisplay::Init()
         * bound it): join it before the number is closed and may be reused,
         * so no wait or callback outlives the device and a reopen on the
         * same number starts a fresh worker with a fresh present-info probe.
         * The worker singleton is built at library load and so outlives
         * every device at static destruction; a build that still destroys
         * it first (the session in another library) closes without the
         * call, the worker's own destructor having joined the thread.
         * Neither this function nor the destructors (the device's and the
         * composition's) log a line of their own: they run at the
         * session's teardown and at static destruction, where hilog may be
         * gone; the "stopping" and "stopped" lines are the
         * worker's, and the refusal below is logged from a live callback.
         */
        if (RedispVsyncWorker::Alive() && !RedispVsyncWorker::GetInstance().Stop()) {
            /* from a vsync callback: the thread cannot join itself, and the
             * number closed under a live thread would be waited on once
             * reused, so nothing is torn down; the destructor comes through
             * here too and does not read the verdict */
            HDF_LOGE("DeInit() from the vsync callback is refused: the device stays open (fd=%d)", mFd);
            return;
        }
        /*
         * The displays release their imports on the number while it is open
         * and go inert: the session keeps its display objects
         * past this call, and a RELEASE_DMABUF from their destructors would
         * land on the closed number, or on the next device's once the
         * number is reused.
         */
        for (auto &entry : mDisplays) {
            entry.second->DeInit();
        }
        close(mFd);
        sOwnerFd = -1;
        mFd = -1;
    }
    mDisplays.clear();
}

std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> RedispDevice::DiscoveryDisplay()
{
    HDF_LOGI("enter, mDisplays.size=%zu", mDisplays.size());
    if (mFd < 0) {
        HDF_LOGE("device not open, no display");
        return mDisplays;
    }
    if (mDisplays.empty()) {
        auto display = std::make_shared<RedispDisplay>(mFd);
        HDF_LOGI("calling RedispDisplay::Init()");
        int32_t ret = display->Init();
        if (ret != DISPLAY_SUCCESS) {
            HDF_LOGE("RedispDisplay::Init failed, ret=%d", ret);
            return mDisplays;
        }
        uint32_t id = display->GetId();
        mDisplays.emplace(id, display);
        HDF_LOGI("display discovered, id=%u", id);
    }
    HDF_LOGI("exit, mDisplays.size=%zu", mDisplays.size());
    return mDisplays;
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
