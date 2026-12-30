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

#ifndef REDISP_DISPLAY_H
#define REDISP_DISPLAY_H

#include <memory>
#include "hdi_display.h"
#include "redisp_vsync_worker.h"

/*
 * Direct scan-out: a frame that is one panel-sized layer in framebuffer
 * memory is imported as it stands, with device composition answered for
 * that layer and no client target asked for.  0 builds the adapter that
 * answers client composition for every layer; the display BUILD.gn sets
 * it from redisp_p7885_direct_scanout.
 */
#ifndef REDISP_P7885_DIRECT_SCANOUT
#define REDISP_P7885_DIRECT_SCANOUT 0
#endif

namespace OHOS {
namespace HDI {
namespace DISPLAY {

class RedispComposition;

/* redisp UAPI definitions */
struct RedispFbDisplayInfo {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t fbSize;
    uint32_t reserved[3];
};

#define REDISP_FB_IOC_MAGIC 'R'
#define REDISP_FB_GET_DISPLAY_INFO _IOR(REDISP_FB_IOC_MAGIC, 0x01, struct RedispFbDisplayInfo)
#define REDISP_FB_COMMIT           _IO(REDISP_FB_IOC_MAGIC, 0x02)
#define REDISP_FB_WAIT_VSYNC       _IO(REDISP_FB_IOC_MAGIC, 0x04)
#define REDISP_FB_FLIP             _IO(REDISP_FB_IOC_MAGIC, 0x05)
#define REDISP_FB_SET_FORMAT       _IOW(REDISP_FB_IOC_MAGIC, 0x06, uint32_t)
#define REDISP_FB_RELEASE_DMABUF   _IO(REDISP_FB_IOC_MAGIC, 0x08)

struct RedispFbDmabufImport {
    int32_t fd;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t reserved[4];
};
#define REDISP_FB_IMPORT_DMABUF _IOW(REDISP_FB_IOC_MAGIC, 0x07, struct RedispFbDmabufImport)

struct RedispFbOverlayConfig {
    uint32_t enable;
    uint32_t format;
    uint32_t x, y;
    uint32_t width, height;
    uint32_t alpha;
    int32_t dmabufFd;
    uint32_t fbOffset;
    uint32_t reserved[3];
};
#define REDISP_FB_SET_OVERLAY _IOW(REDISP_FB_IOC_MAGIC, 0x09, struct RedispFbOverlayConfig)

/* Flip/commit with a present fence: outFenceFd is a sync_file that
 * signals at the frame-start where the new buffer becomes visible
 * (CLOCK_MONOTONIC timestamps). Right behind an import whose update the
 * hardware confirmed, nothing is submitted again: the fence has already
 * signalled, with the time of that update. */
struct RedispFbPresent {
    uint32_t flags;
    int32_t outFenceFd;
    uint64_t seq;
    uint32_t reserved[2];
};
#define REDISP_PRESENT_FLAG_COMMIT_FB (1u << 0)
#define REDISP_FB_PRESENT _IOWR(REDISP_FB_IOC_MAGIC, 0x0C, struct RedispFbPresent)

struct RedispFbPresentInfo {
    uint64_t lastSeq;
    uint64_t lastTimestampNs;
    uint64_t vsyncPeriodNs;
    uint64_t completeCount;
    uint32_t flags;
    uint32_t reserved[3];
};
#define REDISP_PRESENT_CAP_FENCE (1u << 0)
#define REDISP_FB_GET_PRESENT_INFO _IOR(REDISP_FB_IOC_MAGIC, 0x0D, struct RedispFbPresentInfo)

#if REDISP_P7885_DIRECT_SCANOUT
/*
 * A layer as the direct path has to know it.  The Unisoc base layer leaves
 * its region, crop and alpha indeterminate until the client sets them, and
 * stores dup(fence) without reporting a failed dup; this one remembers that
 * each was set and whether the acquire fence of the current buffer was
 * kept.  Every layer of a RedispDisplay is one (CreateHdiLayer()), the
 * client layer included.
 */
class RedispLayer : public HdiLayer {
public:
    explicit RedispLayer(LayerType type) : HdiLayer(type) {}
    int32_t SetLayerRegion(IRect *rect) override;
    int32_t SetLayerCrop(IRect *rect) override;
    int32_t SetLayerAlpha(LayerAlpha *alpha) override;
    int32_t SetLayerBuffer(const BufferHandle *buffer, int32_t fence) override;
    /* the region, the crop and the alpha were each set at least once */
    bool PlacementKnown() const { return mRegionSet && mCropSet && mAlphaSet; }
    /* the current buffer came with an acquire fence this layer could not keep */
    bool AcquireLost() const { return mAcquireLost; }

private:
    bool mRegionSet = false;
    bool mCropSet = false;
    bool mAlphaSet = false;
    bool mAcquireLost = false;
};
#endif

class RedispDisplay : public HdiDisplay {
public:
    explicit RedispDisplay(int fd);
    ~RedispDisplay() override;

    int32_t Init() override;
    /*
     * The device's DeInit() retires its displays between the vsync worker's
     * join and its close(): the composition releases its
     * import on the number while that is open, and the display refuses
     * every later Commit() (one error line per object), WaitForVBlank()
     * (silently) and vsync control, the callback registration and the
     * enable (one error line per object), the session keeping
     * its display objects past the device's teardown and the number being
     * reusable by the next device.  The Unisoc base's hook is empty.
     */
    void DeInit() override;
    int32_t SetDisplayClientBuffer(const BufferHandle *buffer, int32_t fence) override;
    int32_t Commit(int32_t *fence) override;
#if REDISP_P7885_DIRECT_SCANOUT
    /*
     * The Unisoc base asks for the client target on every frame.  A frame
     * the composition scans straight from its one layer has no client
     * layer and needs none, so this answers that no flush is needed: the
     * composer service's client then skips its redraw and sends no client
     * buffer for the frame.
     */
    int32_t PrepareDisplayLayers(bool *needFlushFb) override;
    /* The composition keeps the layer it scans out; it forgets a layer
     * before the base destroys it, and a frame prepared for that layer is
     * then committed as nothing. */
    int32_t DestroyLayer(uint32_t layerId) override;
#endif
    int32_t GetDisplayCapability(DisplayCapability *info) override;
    int32_t GetDisplaySupportedModes(uint32_t *num, DisplayModeInfo *modes) override;
    int32_t GetDisplayMode(uint32_t *modeId) override;
    int32_t SetDisplayMode(uint32_t modeId) override;
    int32_t GetDisplayPowerStatus(DispPowerStatus *status) override;
    int32_t SetDisplayPowerStatus(DispPowerStatus status) override;
    int32_t GetDisplayBacklight(uint32_t *value) override;
    int32_t SetDisplayBacklight(uint32_t value) override;
    int32_t RegDisplayVBlankCallback(VBlankCallback cb, void *data) override;
    int32_t SetDisplayVsyncEnabled(bool enabled) override;
    int32_t WaitForVBlank(uint64_t *ns) override;
    bool IsConnected() override;

    int GetFd() const { return mFd; }
    const RedispFbDisplayInfo &GetInfo() const { return mInfo; }

#if REDISP_P7885_DIRECT_SCANOUT
protected:
    /* every layer of this display is a RedispLayer */
    std::unique_ptr<HdiLayer> CreateHdiLayer(LayerType type) override;
#endif

private:
    int32_t WriteBacklight(uint32_t level);
    /*
     * True for a vsync control that arrived at a retired display, with one
     * error line per object: the worker is bound to whatever device holds
     * the number now.
     */
    bool RetiredVsyncControl();

    /* the device's fd; -1 once DeInit() retired the display */
    int mFd;
    RedispFbDisplayInfo mInfo = {};
    DispPowerStatus mPowerStatus = POWER_STATUS_ON;
    int mBacklightFd = -1;
    uint32_t mBacklightLevel = 255;
    /* owned by mComposer; kept to claim the per-frame present fence */
    RedispComposition *mPostComp = nullptr;
    int mPresentInfoSupport = -1;
    /* the base Init() succeeded once; a second Init() on this object is refused */
    bool mInitDone = false;
    /* Block Commit even if the client ignored a failed buffer update. */
    bool mClientBufferRejected = false;
    /* the retired display's one Commit() refusal line was logged */
    bool mRetiredLogged = false;
    /* and its one vsync-control refusal line */
    bool mRetiredVsyncLogged = false;
};

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS

#endif // REDISP_DISPLAY_H
