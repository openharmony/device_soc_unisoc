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

#include "redisp_display.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <securec.h>
#include "display_log.h"
#include "redisp_composition.h"
#include "hdf_log.h"

namespace {
/* The P7885 display target supplies the path registered by sprd_bl.c. */
#ifndef REDISP_BACKLIGHT_PATH
#define REDISP_BACKLIGHT_PATH "/sys/class/backlight/sprd_backlight/brightness"
#endif
constexpr uint32_t BACKLIGHT_LEVEL_MAX = 255;
}

namespace OHOS {
namespace HDI {
namespace DISPLAY {

RedispDisplay::RedispDisplay(int fd) : mFd(fd) {}

RedispDisplay::~RedispDisplay()
{
    if (mBacklightFd >= 0) {
        close(mBacklightFd);
    }
}

int32_t RedispDisplay::Init()
{
    /* the base Init() takes a new display ID every call (GetIdleId()) and the
     * composer would be replaced under a prepared client layer: one object is
     * initialised once; a failed attempt may be retried */
    if (mInitDone) {
        HDF_LOGE("display %u already initialised, a second Init() on one object is refused", GetId());
        return DISPLAY_FAILURE;
    }

    int ret = ioctl(mFd, REDISP_FB_GET_DISPLAY_INFO, &mInfo);
    if (ret < 0) {
        return DISPLAY_FAILURE;
    }

    /* Don't call GetIdleId() here — HdiDisplay::Init() assigns mId.
     * Calling it twice leaks an ID and pushes our display to ID 1
     * instead of 0, which can break boot animation. */

    auto preComp = std::make_unique<RedispPreComposition>();
    auto postComp = std::make_unique<RedispComposition>(mFd, mInfo);
    postComp->Init();
    mPostComp = postComp.get();
    mComposer = std::make_unique<HdiComposer>(std::move(preComp), std::move(postComp));

    if (RedispVsyncWorker::GetInstance().Init(mFd) != DISPLAY_SUCCESS) {
        /* no vsync, no display: the caller learns it, the base Init() does not run */
        return DISPLAY_FAILURE;
    }

    int blFd = open(REDISP_BACKLIGHT_PATH, O_RDONLY | O_CLOEXEC);
    if (blFd >= 0) {
        char buf[12] = {};
        if (read(blFd, buf, sizeof(buf) - 1) > 0) {
            uint32_t level = static_cast<uint32_t>(strtoul(buf, nullptr, 10));
            if (level > 0 && level <= BACKLIGHT_LEVEL_MAX) {
                mBacklightLevel = level;
            }
        }
        close(blFd);
    }

    ret = HdiDisplay::Init();
    if (ret == DISPLAY_SUCCESS) {
        mInitDone = true;
    }
    return ret;
}

void RedispDisplay::DeInit()
{
    if (mPostComp != nullptr) {
        mPostComp->Release();
    }
    mFd = -1;
}

int32_t RedispDisplay::SetDisplayClientBuffer(const BufferHandle *buffer, int32_t fence)
{
    mClientBufferRejected = true;
    if (buffer == nullptr || mClientLayer == nullptr) {
        return DISPLAY_NULL_PTR;
    }
    int32_t ret = HdiDisplay::SetDisplayClientBuffer(buffer, fence);
    if (ret != DISPLAY_SUCCESS) {
        return ret;
    }
    /* HdiLayer stores dup(fence) without reporting a failed dup.
     * Only the caller can distinguish that failure from an absent fence. */
    if (fence >= 0 && mClientLayer->GetAcquireFenceFd() < 0) {
        DISPLAY_LOGE("could not retain acquire fence %{public}d, rejecting client buffer", fence);
        return DISPLAY_FAILURE;
    }
    mClientBufferRejected = false;
    return DISPLAY_SUCCESS;
}

#if REDISP_P7885_DIRECT_SCANOUT
int32_t RedispLayer::SetLayerRegion(IRect *rect)
{
    int32_t ret = HdiLayer::SetLayerRegion(rect);
    if (ret == DISPLAY_SUCCESS) {
        mRegionSet = true;
    }
    return ret;
}

int32_t RedispLayer::SetLayerCrop(IRect *rect)
{
    int32_t ret = HdiLayer::SetLayerCrop(rect);
    if (ret == DISPLAY_SUCCESS) {
        mCropSet = true;
    }
    return ret;
}

int32_t RedispLayer::SetLayerAlpha(LayerAlpha *alpha)
{
    int32_t ret = HdiLayer::SetLayerAlpha(alpha);
    if (ret == DISPLAY_SUCCESS) {
        mAlphaSet = true;
    }
    return ret;
}

int32_t RedispLayer::SetLayerBuffer(const BufferHandle *buffer, int32_t fence)
{
    int32_t ret = HdiLayer::SetLayerBuffer(buffer, fence);
    /* The base keeps dup(fence) and reports nothing: no fd for a fence it
     * was given is a dup that failed.  A buffer whose fence is lost is not
     * scanned out directly; the client composes it and waits itself. */
    mAcquireLost = (ret == DISPLAY_SUCCESS && fence >= 0 && GetAcquireFenceFd() < 0);
    return ret;
}

std::unique_ptr<HdiLayer> RedispDisplay::CreateHdiLayer(LayerType type)
{
    return std::make_unique<RedispLayer>(type);
}

int32_t RedispDisplay::PrepareDisplayLayers(bool *needFlushFb)
{
    int32_t ret = HdiDisplay::PrepareDisplayLayers(needFlushFb);
    if (ret != DISPLAY_SUCCESS || needFlushFb == nullptr || mPostComp == nullptr) {
        return ret;
    }
    if (mPostComp->IsDirect()) {
        *needFlushFb = false;
        return ret;
    }
    /* The base lists a layer once, when it writes its answer over the type.
     * A client that then gives the frame up keeps the types of its last
     * complete frame, does not send a type that equals the one kept, and
     * leaves a layer it holds as device-composed out of its target. */
    mChangeLayers.clear();
    for (HdiLayer *layer : mLayers) {
        if (layer->IsVisible()) {
            mChangeLayers.push_back(layer);
        }
    }
    return ret;
}

int32_t RedispDisplay::DestroyLayer(uint32_t layerId)
{
    auto iter = mLayersMap.find(layerId);
    if (iter != mLayersMap.end()) {
        HdiLayer *layer = iter->second.get();
        if (mPostComp != nullptr) {
            mPostComp->ForgetLayer(layer);
        }
        mChangeLayers.erase(std::remove(mChangeLayers.begin(), mChangeLayers.end(), layer), mChangeLayers.end());
    }
    return HdiDisplay::DestroyLayer(layerId);
}
#endif

int32_t RedispDisplay::Commit(int32_t *fence)
{
    /* retired: the device closed the number (DeInit()); the base's Commit()
     * would run the composer on it, so nothing runs, one line per object */
    if (mFd < 0) {
        if (!mRetiredLogged) {
            HDF_LOGE("display %u is retired, its device closed the number: the commit is refused", GetId());
            mRetiredLogged = true;
        }
        if (fence != nullptr) {
            *fence = -1;
        }
        return DISPLAY_FAILURE;
    }
#if REDISP_P7885_DIRECT_SCANOUT
    /* a frame scanned straight from its layer has no client buffer: one
     * that was rejected for an earlier frame does not concern it */
    bool clientFrame = (mPostComp == nullptr) || !mPostComp->IsDirect();
#else
    const bool clientFrame = true;
#endif
    if (mClientBufferRejected && clientFrame) {
        if (fence != nullptr) {
            *fence = -1;
        }
        return DISPLAY_FAILURE;
    }
    int32_t ret = HdiDisplay::Commit(fence);

    /*
     * The Unisoc base class runs the composer's Commit() without looking
     * at its result and answers DISPLAY_SUCCESS with a dup of the client
     * layer's release fence (core/hdi_display.cpp:204-211), so a refused import
     * would reach the composer service as a presented frame.  Ask the
     * post-composition what its Apply() did; a commit that ran none
     * presented nothing.  A failed frame hands back no fence.
     */
    int32_t applied = (mPostComp != nullptr) ? mPostComp->TakeApplyStatus() : DISPLAY_FAILURE;
    if (ret != DISPLAY_SUCCESS || applied != DISPLAY_SUCCESS) {
        if (fence != nullptr && *fence >= 0) {
            close(*fence);
            *fence = -1;
        }
        return (ret != DISPLAY_SUCCESS) ? ret : applied;
    }
#if REDISP_P7885_SINGLE_SUBMIT
    mPostComp->RecordAccepted();
#endif
    if (fence == nullptr) {
        return ret;
    }

    /*
     * The base class hands back a dup of the client layer release
     * fence, which this pipeline never populates (-1).  Replace it
     * with the kernel present fence so the composer service and FPS
     * tools observe real on-screen times.
     */
    int presentFd = (mPostComp != nullptr) ? mPostComp->TakePresentFence() : -1;
    if (presentFd >= 0) {
        if (*fence >= 0) {
            close(*fence);
        }
        *fence = presentFd;
    }
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::GetDisplayCapability(DisplayCapability *info)
{
    HDF_LOGI("enter");
    if (info == nullptr) {
        return DISPLAY_NULL_PTR;
    }
    /* a value reset: the generated type owns a std::string and a vector */
    *info = DisplayCapability{};
    info->type = DISP_INTF_MIPI;
    info->phyWidth = mInfo.width;
    info->phyHeight = mInfo.height;
    info->supportLayers = 2;
    info->virtualDispCount = 0;
    info->supportWriteBack = false;
    info->propertyCount = 0;
    info->name = "redisp0";   /* the node name, /dev/redisp0 */
    HDF_LOGI("capability: %ux%u, type=%d, layers=%u",
           info->phyWidth, info->phyHeight, info->type, info->supportLayers);
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::GetDisplaySupportedModes(uint32_t *num, DisplayModeInfo *modes)
{
  DISPLAY_LOGI();
    if (num == nullptr) {
        return DISPLAY_NULL_PTR;
    }
    *num = 1;
    if (modes != nullptr) {
        modes[0].width = mInfo.width;
        modes[0].height = mInfo.height;
        modes[0].freshRate = 60;
        modes[0].id = 0;
    }
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::GetDisplayMode(uint32_t *modeId)
{
  DISPLAY_LOGI();
    if (modeId == nullptr) {
        return DISPLAY_NULL_PTR;
    }
    *modeId = 0;
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::SetDisplayMode(uint32_t modeId)
{
    if (modeId != 0) {
        return DISPLAY_NOT_SUPPORT;
    }
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::GetDisplayPowerStatus(DispPowerStatus *status)
{
    if (status == nullptr) {
        return DISPLAY_NULL_PTR;
    }
    *status = mPowerStatus;
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::SetDisplayPowerStatus(DispPowerStatus status)
{
    /* The kernel keeps scanning out in the non-ON states; the visible
     * on/off comes from the backlight (PWM duty 0 at level 0). If this
     * returned success without touching hardware, PowerMgr's screen state
     * would diverge from the panel (lit lockscreen, double power-press). */
    int32_t ret;
    switch (status) {
        case POWER_STATUS_ON:
            ret = WriteBacklight(mBacklightLevel > 0 ? mBacklightLevel : BACKLIGHT_LEVEL_MAX);
            break;
        case POWER_STATUS_STANDBY:
        case POWER_STATUS_SUSPEND:
        case POWER_STATUS_OFF:
            ret = WriteBacklight(0);
            break;
        default:
            return DISPLAY_NOT_SUPPORT;
    }
    if (ret != DISPLAY_SUCCESS) {
        HDF_LOGE("power status %d: backlight write failed", status);
        return ret;
    }
    HDF_LOGI("power status %d -> %d", mPowerStatus, status);
    mPowerStatus = status;
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::GetDisplayBacklight(uint32_t *value)
{
    if (value == nullptr) {
        return DISPLAY_NULL_PTR;
    }
    *value = mBacklightLevel;
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::SetDisplayBacklight(uint32_t value)
{
    if (value > BACKLIGHT_LEVEL_MAX) {
        value = BACKLIGHT_LEVEL_MAX;
    }
    mBacklightLevel = value;
    if (mPowerStatus != POWER_STATUS_ON) {
        /* remember the level, apply it on the next POWER_STATUS_ON */
        return DISPLAY_SUCCESS;
    }
    return WriteBacklight(value);
}

int32_t RedispDisplay::WriteBacklight(uint32_t level)
{
    if (mBacklightFd < 0) {
        mBacklightFd = open(REDISP_BACKLIGHT_PATH, O_WRONLY | O_CLOEXEC);
        if (mBacklightFd < 0) {
            HDF_LOGE("open %s failed: %s", REDISP_BACKLIGHT_PATH, strerror(errno));
            return DISPLAY_NOT_SUPPORT;
        }
    }
    char buf[12];
    int len = sprintf_s(buf, sizeof(buf), "%u\n", level);
    if (len <= 0) {
        return DISPLAY_FAILURE;
    }
    if (pwrite(mBacklightFd, buf, len, 0) != len) {
        HDF_LOGE("write backlight %u failed: %s", level, strerror(errno));
        return DISPLAY_FAILURE;
    }
    return DISPLAY_SUCCESS;
}

/*
 * A vsync control (the callback registration, the enable) on a retired
 * display: the device closed the number, the worker is bound to whatever
 * device holds it now, and a clear or a disable made here would reach
 * that device's consumer -- the service registered through the display of
 * the device that holds the node, and the worker keeps the callback
 * across a rebind because it is the consumer's, not the device's.
 * Refused with one error line per object.  A consumer clearing
 * before its data dies is not left without a way out: the session's
 * DeInit() clears the callback through the worker itself, not through a
 * display, and a display whose device still holds the node answers as it
 * always did.
 */
bool RedispDisplay::RetiredVsyncControl()
{
    if (mFd >= 0) {
        return false;
    }
    if (!mRetiredVsyncLogged) {
        HDF_LOGE("display %u is retired, its device closed the number: the vsync control is refused", GetId());
        mRetiredVsyncLogged = true;
    }
    return true;
}

int32_t RedispDisplay::RegDisplayVBlankCallback(VBlankCallback cb, void *data)
{
  DISPLAY_LOGI();
    if (RetiredVsyncControl()) {
        return DISPLAY_FAILURE;
    }
    /* a null callback clears the worker's: the base VsyncCallBack::Vsync()
     * would log an error at every vsync for a wrapped null function */
    std::shared_ptr<VsyncCallBack> vsyncCb;
    if (cb != nullptr) {
        vsyncCb = std::make_shared<VsyncCallBack>(cb, data);
    }
    RedispVsyncWorker::GetInstance().ReqesterVBlankCb(vsyncCb);
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::SetDisplayVsyncEnabled(bool enabled)
{
    if (RetiredVsyncControl()) {
        return DISPLAY_FAILURE;
    }
    RedispVsyncWorker::GetInstance().EnableVsync(enabled);
    return DISPLAY_SUCCESS;
}

int32_t RedispDisplay::WaitForVBlank(uint64_t *ns)
{
    /* retired (DeInit()): no wait on a closed or reused number, no line */
    if (mFd < 0) {
        return DISPLAY_FAILURE;
    }
    int ret = ioctl(mFd, REDISP_FB_WAIT_VSYNC);
    if (ret < 0) {
        return DISPLAY_FAILURE;
    }
    if (ns != nullptr) {
        /* Prefer the kernel frame-start timestamp; it matches the
         * present fences handed out by Commit(). */
        if (mPresentInfoSupport != 0) {
            RedispFbPresentInfo info = {};
            int qret = ioctl(mFd, REDISP_FB_GET_PRESENT_INFO, &info);
            if (qret == 0 && info.lastTimestampNs != 0) {
                mPresentInfoSupport = 1;
                *ns = info.lastTimestampNs;
                return DISPLAY_SUCCESS;
            }
            /* Latch off only on a real ENOTTY from THIS call: a
             * successful query with no frame yet (boot) must not
             * read stale errno and lose hardware timestamps for
             * the life of the process. */
            if (qret < 0 && errno == ENOTTY) {
                mPresentInfoSupport = 0;
            }
        }
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        *ns = (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
    }
    return DISPLAY_SUCCESS;
}

bool RedispDisplay::IsConnected()
{
    return true;
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
