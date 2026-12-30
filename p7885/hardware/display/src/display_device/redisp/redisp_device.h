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

#ifndef REDISP_DEVICE_H
#define REDISP_DEVICE_H

#include <memory>
#include <unordered_map>
#include "hdi_device_interface.h"
#include "hdi_display.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

class RedispDevice : public HdiDeviceInterface {
public:
    /*
     * Opens /dev/redisp0 for a new device.  Refused (nullptr, one error
     * line) while a live device still owns the node: the vsync worker is
     * bound to one fd, so the owner is DeInit()ed first.
     */
    static std::shared_ptr<HdiDeviceInterface> Create();
    /* the fd of the device that owns the node, -1 when none does */
    static int GetFd();

    explicit RedispDevice(int fd);
    ~RedispDevice() override;

    int32_t Init() override;
    /*
     * Stops and joins the vsync worker (while it is alive), retires the
     * displays it discovered (each releases its import on the number and
     * refuses later commits, see RedispDisplay::DeInit()), closes this
     * object's fd and releases the node; the object is inert afterwards
     * (Init() and DiscoveryDisplay() fail) and a later Create() may open
     * the node again.  Idempotent.  Refused with one error line from the
     * vsync worker's own thread (a consumer's callback): the device stays
     * open and the thread goes on.
     */
    void DeInit() override;
    std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> DiscoveryDisplay() override;

private:
    /* this object's fd, -1 once DeInit() closed it */
    int mFd = -1;
    IdMapPtr<HdiDisplay> mDisplays;
    /*
     * The fd of the one live device, -1 between its DeInit() and the next
     * Create(); the session's thread creates and tears down devices, so
     * no lock.  A device closes its own fd (mFd) and nothing else, so a
     * retired device's destructor cannot close the active one's.
     */
    static int sOwnerFd;
};

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS

#endif // REDISP_DEVICE_H
