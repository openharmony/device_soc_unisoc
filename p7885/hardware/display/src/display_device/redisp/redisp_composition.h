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

#ifndef REDISP_COMPOSITION_H
#define REDISP_COMPOSITION_H

#include "hdi_composer.h"
#include "redisp_display.h"

#ifndef REDISP_P7885_SINGLE_SUBMIT
#define REDISP_P7885_SINGLE_SUBMIT 0
#endif

namespace OHOS {
namespace HDI {
namespace DISPLAY {

/*
 * No-op pre-composition: marks all layers as COMPOSITION_CLIENT so
 * the GPU compositor handles everything.  Required because HdiComposer
 * fails if pre-comp is nullptr.  The post-composition, which runs after
 * it, may answer device composition for the one layer it scans out
 * directly (REDISP_P7885_DIRECT_SCANOUT).
 */
class RedispPreComposition : public HdiComposition {
public:
    int32_t SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer) override;
    int32_t Apply(bool modeSet) override;
};

/*
 * Post-composition: imports the client-composited buffer into redisp via
 * DMA-BUF. The P7885 single-submission build can finish at the checked
 * import, and asks PRESENT for nothing but that frame's fence. Other
 * configurations also request a present or legacy flip.
 * With REDISP_P7885_DIRECT_SCANOUT a frame that is one panel-sized layer
 * in framebuffer memory is imported as it stands instead: the layer is
 * answered device composition, and the client composes nothing.
 */
class RedispComposition : public HdiComposition {
public:
    RedispComposition(int fd, const RedispFbDisplayInfo &info);
    ~RedispComposition() override;

    int32_t Init() override;
    int32_t SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer) override;
    int32_t Apply(bool modeSet) override;

#if REDISP_P7885_DIRECT_SCANOUT
    /* True from a SetLayers() that chose the frame's one layer until one
     * that did not, or until that layer is forgotten: the next Apply()
     * imports the layer's buffer and no client buffer is expected. */
    bool IsDirect() const { return mDirectLayer != nullptr; }
    /* The display destroys @layer: if it is the one the frame was prepared
     * for, that prepare is void and Apply() presents nothing until the
     * next SetLayers().  The client was answered that no client target is
     * wanted, so what the client layer holds is an earlier frame.
     */
    void ForgetLayer(const HdiLayer *layer);
#endif

    /* Hand the present fence of the last Apply() to the caller (ownership
     * moves; -1 when that frame has none). */
    int TakePresentFence();
    /* The status the last Apply() returned, DISPLAY_FAILURE until the next
     * one: the Unisoc base HdiDisplay::Commit() does not look at the
     * composer's result, so RedispDisplay::Commit() asks here. */
    int32_t TakeApplyStatus();
#if REDISP_P7885_SINGLE_SUBMIT
    /* Called only when both the base Commit and this Apply succeeded. */
    void RecordAccepted();
#endif
    /*
     * Releases the import on the device's number while that is still open:
     * RedispDisplay::DeInit() calls it for the device, between the vsync
     * worker's join and the close(), so no RELEASE_DMABUF lands on a closed
     * number or on the next device's once the number is reused;
     * the destructor calls it too, for a composition whose device
     * never did.  Apply() refuses silently afterwards.  Idempotent.
     */
    void Release();

private:
    int32_t ImportAndFlip(HdiLayerBuffer *buffer);
    int32_t PresentFlip();
    void DropPresentFence();
#if REDISP_P7885_SINGLE_SUBMIT
    void AskPresentFence();
#endif
    bool RefusedIsNew(int32_t dmabufFd);
    int32_t ImportRefused(int err, int32_t dmabufFd, int32_t w, int32_t h, int32_t have, int64_t need);

#if REDISP_P7885_DIRECT_SCANOUT
    HdiLayer *DirectCandidate(std::vector<HdiLayer *> &layers) const;
    void DirectRefused();
#endif

    /* the device's fd; -1 once Release() ran */
    int mFd;
    RedispFbDisplayInfo mInfo;
    HdiLayer *mClientLayer = nullptr;
#if REDISP_P7885_DIRECT_SCANOUT
    /* the layer the next Apply() imports instead of the client layer;
     * owned by the display, nullptr for a client-composed frame */
    HdiLayer *mDirectLayer = nullptr;
    /* the layer the frame was prepared for was destroyed before the commit:
     * every Apply() fails until the next SetLayers() */
    bool mPrepareVoid = false;
    /* the kernel refused a layer buffer for what it is: client composition
     * for every frame from then on, until the display is initialised again */
    bool mDirectOff = false;
    /* direct imports refused with ENOSPC in a row; capacity clears within
     * two frame starts, an extent the kernel measured short never does */
    unsigned mDirectNoSpace = 0;
    static constexpr unsigned kDirectNoSpaceLimit = 3;
    /* the errno of this Apply()'s import, 0 when the kernel was not asked */
    int mFrameErrno = 0;
    /* the last Apply() landed a layer buffer, not the client's */
    bool mAppliedDirect = false;
#if REDISP_P7885_SINGLE_SUBMIT
    /* accepted submissions that were scanned straight from the layer */
    uint64_t mDirectAccepted = 0;
#endif
#endif
    /* an import went through, so the destructor's RELEASE has work */
    bool mImported = false;
#if REDISP_P7885_SINGLE_SUBMIT
    /* Per composition, on the same serialized path as import and release.
     * No claim about unique content, frame starts or physical visibility. */
    bool mSingleSubmit = false;
    uint64_t mAccepted = 0;
    uint64_t mStartNs = 0;
    uint64_t mLastReportNs = 0;
    void ReportAccepted(const char *state, uint64_t now) const;
    /* fences the kernel refused in a row and the last errno, logged as the
     * refused imports are */
    unsigned mFenceRefused = 0;
    int mFenceErrno = 0;
#endif
    /* the last eight fds whose buffer was refused and logged (unknown format
     * or padded stride): one log line per fd while it stays among them */
    static constexpr unsigned kRefusedFds = 8;
    int32_t mRefusedFds[kRefusedFds] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    unsigned mRefusedNext = 0;
    /* -1 unknown, 0 the kernel answered ENOSYS (no frame-start source or
     * import hook: static for this instance, the next one asks again),
     * 1 an import went through */
    int mImportSupport = -1;
    /* submissions turned away by that latch, for its reminder line */
    unsigned mUnsupportedRefused = 0;
    static constexpr unsigned kUnsupportedLogPeriod = 4096;
    /* imports the kernel refused in a row and the last errno: a line at the
     * first, at each change of errno and every 256th, one more when the next
     * import lands */
    unsigned mRefusedRun = 0;
    int mLastErrno = 0;
    static constexpr unsigned kRefusedLogPeriod = 256;
    int mPresentFence = -1;
    /* -1 unknown, 0 kernel lacks REDISP_FB_PRESENT or has its fences
     * switched off, 1 supported */
    int mPresentSupport = -1;
    uint64_t mPresentSeq = 0;
    /* what the last Apply() returned, taken by TakeApplyStatus() */
    int32_t mApplyStatus = DISPLAY_FAILURE;
};

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS

#endif // REDISP_COMPOSITION_H
