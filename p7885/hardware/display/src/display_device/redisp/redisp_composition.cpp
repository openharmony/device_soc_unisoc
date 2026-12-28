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

#include "redisp_composition.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/ioctl.h>
#include <unistd.h>
#include "display_log.h"
#include "libsync.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

struct KernLogMsg {
    unsigned int level;
    unsigned int len;
    char msg[256];
};
#define KERNLOG_IOCTL _IOW('R', 0x0A, struct KernLogMsg)

static void KernLog(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void KernLog(int fd, const char *fmt, ...)
{
    if (fd < 0) return;
    struct KernLogMsg lmsg = {};
    va_list ap;
    va_start(ap, fmt);
    lmsg.len = vsnprintf(lmsg.msg, sizeof(lmsg.msg) - 1, fmt, ap);
    va_end(ap);
    if (lmsg.len > (unsigned int)(sizeof(lmsg.msg) - 1))
        lmsg.len = sizeof(lmsg.msg) - 1;
    lmsg.level = 0;
    ioctl(fd, KERNLOG_IOCTL, &lmsg);
}

/* redisp backend accepted formats */
static constexpr uint32_t REDISP_FORMAT_XRGB8888 = 0x34325258; /* VOP2 native: byte order B,G,R,X */
static constexpr uint32_t REDISP_FORMAT_RGBA8888 = 0x34324152; /* GPU RGBA:    byte order R,G,B,A */
static constexpr uint32_t REDISP_FORMAT_NV12     = 0x3231564E; /* YCbCr 420SP */
static constexpr uint32_t REDISP_FORMAT_NV21     = 0x3132564E; /* YCrCb 420SP */

static uint32_t ToRedispImportFourcc(int32_t pixelFormat)
{
    switch (pixelFormat) {
        case PIXEL_FMT_RGBX_8888:
        case PIXEL_FMT_RGBA_8888:
            return REDISP_FORMAT_RGBA8888;
        case PIXEL_FMT_BGRX_8888:
        case PIXEL_FMT_BGRA_8888:
            return REDISP_FORMAT_XRGB8888;
        case PIXEL_FMT_YCBCR_420_SP:
            return REDISP_FORMAT_NV12;
        case PIXEL_FMT_YCRCB_420_SP:
            return REDISP_FORMAT_NV21;
        default:
            /* a code this glue cannot name would scan out as whatever it was called */
            return 0;
    }
}

/*
 * The row pitch REDISP_FB_IMPORT_DMABUF implies: the import carries width
 * and height only, so the kernel reads each row as width pixels, 4 bytes
 * a pixel for the 32-bit formats and 1 for the 4:2:0 luma plane.  0 for
 * a FourCC this table does not know (0 included); the guard refuses it.
 */
static int32_t TightPitch(uint32_t fourcc, int32_t width)
{
    switch (fourcc) {
        case REDISP_FORMAT_XRGB8888:
        case REDISP_FORMAT_RGBA8888:
            return width * 4;
        case REDISP_FORMAT_NV12:
        case REDISP_FORMAT_NV21:
            return width;
        default:
            return 0;
    }
}

/*
 * The bytes the import reads, as redisp_format_size() counts them
 * (redisp_core.c): pixels times 4 for the 32-bit formats, times 3/2 for
 * the 4:2:0 codes (an 8-bit luma plane, then the interleaved chroma).  0
 * for a FourCC the table does not know.
 */
static int64_t TightSize(uint32_t fourcc, int32_t width, int32_t height)
{
    int64_t pixels = static_cast<int64_t>(width) * height;

    switch (fourcc) {
        case REDISP_FORMAT_XRGB8888:
        case REDISP_FORMAT_RGBA8888:
            return pixels * 4;
        case REDISP_FORMAT_NV12:
        case REDISP_FORMAT_NV21:
            return pixels * 3 / 2;
        default:
            return 0;
    }
}

/*
 * The errnos REDISP_FB_IMPORT_DMABUF answers, by name (part of the frozen
 * ABI); any other as "errno N", written into fallback.
 */
static const char *ErrnoName(int err, char *fallback, size_t size)
{
    switch (err) {
        case ENOSYS:
            return "ENOSYS";
        case ENOSPC:
            return "ENOSPC";
        case EINVAL:
            return "EINVAL";
        case ETIMEDOUT:
            return "ETIMEDOUT";
        case EBUSY:
            return "EBUSY";
        case ENODEV:
            return "ENODEV";
        case ENOTTY:
            return "ENOTTY";
        case EBADF:
            return "EBADF";
        default:
            snprintf(fallback, size, "errno %d", err);
            return fallback;
    }
}

/* ------------------------------------------------------------------ */
/* RedispPreComposition -- no-op, forces client composition      */
/* ------------------------------------------------------------------ */

int32_t RedispPreComposition::SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer)
{
    (void)clientLayer;
    mCompLayers.clear();
    for (auto &layer : layers) {
        if (layer == nullptr) {
            continue;
        }
        layer->SetDeviceSelect(COMPOSITION_CLIENT);
        mCompLayers.push_back(layer);
    }
    return DISPLAY_SUCCESS;
}

int32_t RedispPreComposition::Apply(bool modeSet)
{
    (void)modeSet;
    return DISPLAY_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* RedispComposition -- post-composition via redisp       */
/* ------------------------------------------------------------------ */

RedispComposition::RedispComposition(int fd, const RedispFbDisplayInfo &info)
    : mFd(fd), mInfo(info) {}

RedispComposition::~RedispComposition()
{
    DropPresentFence();
    Release();
}

#if REDISP_P7885_SINGLE_SUBMIT
static constexpr uint64_t kNsPerSecond = 1000000000ULL;

static uint64_t MonotonicNs()
{
    struct timespec now = {};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return static_cast<uint64_t>(now.tv_sec) * kNsPerSecond + now.tv_nsec;
}

void RedispComposition::ReportAccepted(const char *state, uint64_t now) const
{
    /* The kernel can rate-limit the relay. Repeat the start time so a lost
     * start record cannot quietly join samples across display instances. */
#if REDISP_P7885_DIRECT_SCANOUT
    /* direct: how many of the total were scanned straight from the layer.
     * Appended, so a reader of the four fields before it reads them as
     * before. */
    KernLog(mFd, "REDISP_HDI_ACCEPTED: total=%llu state=%s monotonic_ns=%llu start_ns=%llu direct=%llu",
            static_cast<unsigned long long>(mAccepted), state, static_cast<unsigned long long>(now),
            static_cast<unsigned long long>(mStartNs), static_cast<unsigned long long>(mDirectAccepted));
#else
    KernLog(mFd, "REDISP_HDI_ACCEPTED: total=%llu state=%s monotonic_ns=%llu start_ns=%llu",
            static_cast<unsigned long long>(mAccepted), state, static_cast<unsigned long long>(now),
            static_cast<unsigned long long>(mStartNs));
#endif
}
#endif

void RedispComposition::Release()
{
#if REDISP_P7885_SINGLE_SUBMIT
    if (mSingleSubmit && mFd >= 0) {
        ReportAccepted("final", MonotonicNs());
    }
#endif
    if (mImported) {
        ioctl(mFd, REDISP_FB_RELEASE_DMABUF);
        mImported = false;
    }
    mFd = -1;
}

int32_t RedispComposition::Init()
{
    (void)mInfo;
#if REDISP_P7885_SINGLE_SUBMIT
    /* The matching SPRD driver checks the import even with commit_wait=0,
     * and a PRESENT right behind it gives the fence without a second
     * update. That is a build-time pairing. GET_PRESENT_INFO only tells us
     * whether there are fences. Fail closed on an unknown reply. */
    RedispFbPresentInfo info = {};
    info.flags = ~0u;
    mSingleSubmit = ioctl(mFd, REDISP_FB_GET_PRESENT_INFO, &info) == 0 &&
                    (info.flags & ~REDISP_PRESENT_CAP_FENCE) == 0 &&
                    info.reserved[0] == 0 && info.reserved[1] == 0 && info.reserved[2] == 0;
    if (mSingleSubmit) {
        mPresentSupport = (info.flags & REDISP_PRESENT_CAP_FENCE) != 0 ? 1 : 0;
        mStartNs = MonotonicNs();
        ReportAccepted("start", mStartNs);
    }
#endif
    return DISPLAY_SUCCESS;
}

#if REDISP_P7885_SINGLE_SUBMIT
void RedispComposition::RecordAccepted()
{
    if (!mSingleSubmit) {
        return;
    }
    ++mAccepted;
#if REDISP_P7885_DIRECT_SCANOUT
    if (mAppliedDirect) {
        ++mDirectAccepted;
    }
#endif
    uint64_t ns = MonotonicNs();
    if (ns != 0 && (mLastReportNs == 0 || ns - mLastReportNs >= kNsPerSecond)) {
        ReportAccepted("sample", ns);
        mLastReportNs = ns;
    }
}
#endif

#if REDISP_P7885_DIRECT_SCANOUT
/*
 * The frame's one layer when the kernel can scan it out as it stands, or
 * nullptr for client composition.  What makes a layer one:
 *
 * - it is the only visible layer, and the client asked device composition
 *   for it (the Unisoc base rewrites a layer's type only for a change it
 *   reported, and the client sends the type again before the next frame);
 * - its buffer is the panel's size in a 32-bit format the import names,
 *   rows at the tight pitch, no shorter than the import reads: the layout
 *   guard of ImportAndFlip(), asked here so that a buffer it would refuse
 *   is composed by the client instead of failing the frame;
 * - the buffer is framebuffer memory (HBM_USE_MEM_FB) and not protected:
 *   the product's buffer VDI gives exactly those panel-sized buffers one
 *   contiguous segment under 4 GiB, which
 *   is what the SPRD layer registers take.  The kernel has the last word:
 *   see DirectRefused();
 * - it covers the panel unscaled and unrotated, crop and region both the
 *   whole buffer at the origin, with no plane alpha.  The blend mode and
 *   the pixel alpha do not matter under it: nothing lies below the one
 *   layer, and the SPRD backend programs the layer opaque;
 * - its placement was set, and its acquire fence was kept (RedispLayer).
 *
 * The stock DRM composer scans the same layer from a plane on the same
 * terms; this adds nothing the vendor path does not already do with it.
 */
HdiLayer *RedispComposition::DirectCandidate(std::vector<HdiLayer *> &layers) const
{
    if (mDirectOff || mFd < 0 || mImportSupport == 0 || layers.size() != 1 || layers[0] == nullptr) {
        return nullptr;
    }
    RedispLayer *layer = static_cast<RedispLayer *>(layers[0]);
    if (layer->GetCompositionType() != COMPOSITION_DEVICE || !layer->PlacementKnown() || layer->AcquireLost()) {
        return nullptr;
    }
    HdiLayerBuffer *buffer = layer->GetCurrentBuffer();
    if (buffer == nullptr || buffer->GetFb() < 0) {
        return nullptr;
    }
    int32_t w = buffer->GetWidth();
    int32_t h = buffer->GetHeight();
    if (w <= 0 || h <= 0 || static_cast<uint32_t>(w) != mInfo.width || static_cast<uint32_t>(h) != mInfo.height) {
        return nullptr;
    }
    uint32_t fourcc = ToRedispImportFourcc(buffer->GetFormat());
    if (fourcc != REDISP_FORMAT_RGBA8888 && fourcc != REDISP_FORMAT_XRGB8888) {
        return nullptr;
    }
    int32_t have = buffer->mHandle.size;
    if (buffer->GetStride() != TightPitch(fourcc, w) || (have > 0 && have < TightSize(fourcc, w, h))) {
        return nullptr;
    }
    uint64_t usage = buffer->mHandle.usage;
    if ((usage & HBM_USE_MEM_FB) == 0 || (usage & HBM_USE_PROTECTED) != 0) {
        return nullptr;
    }
    const IRect &crop = layer->GetLayerCrop();
    const IRect &rect = layer->GetLayerDisplayRect();
    if (crop.x != 0 || crop.y != 0 || crop.w != w || crop.h != h ||
        rect.x != 0 || rect.y != 0 || rect.w != w || rect.h != h) {
        return nullptr;
    }
    if (layer->GetTransFormType() != ROTATE_NONE) {
        return nullptr;
    }
    const LayerAlpha &alpha = layer->GetAlpha();
    if (alpha.enGlobalAlpha && alpha.gAlpha != 255) {
        return nullptr;
    }
    return layer;
}

/*
 * The layer a frame was prepared for is destroyed before the commit.  The
 * prepare answered device composition for it and asked for no client
 * target, so the client composed nothing for this frame: the client layer
 * still holds the buffer of an earlier frame, older than every frame
 * scanned from a layer since.  Importing it would put that old picture
 * back on the glass and count it as a submission.  The prepare is void
 * instead: Apply() fails without asking the kernel, and the next
 * SetLayers() decides afresh.
 */
void RedispComposition::ForgetLayer(const HdiLayer *layer)
{
    if (layer == nullptr || layer != mDirectLayer) {
        return;
    }
    mDirectLayer = nullptr;
    mCompLayers.clear();
    mPrepareVoid = true;
    DISPLAY_LOGE("the layer prepared for direct scan-out was destroyed before its commit: nothing is presented "
                 "until the next prepare");
    KernLog(mFd, "REDISP_HDI: direct layer destroyed before its commit");
}

/*
 * The import of a layer buffer failed.  An errno that names the buffer
 * turns the direct path off for this composition: the next SetLayers()
 * answers client composition again, and
 * keeps doing so until the display is initialised again.  One failed
 * frame is the price, and the client target it composes afterwards is
 * the kind of buffer that has always been imported.
 *
 * Not turned off for: no kernel verdict (the acquire wait, the layout
 * guard), nor ETIMEDOUT, EBUSY, ENODEV and EINTR, which are the latch and
 * the pipeline and would fail a client target the same way.  ENOSPC is
 * capacity, which clears within two frame starts, or an extent the kernel
 * measured short, which never does: the third in a row turns it off.
 */
void RedispComposition::DirectRefused()
{
    switch (mFrameErrno) {
        case 0:
        case ETIMEDOUT:
        case EBUSY:
        case ENODEV:
        case EINTR:
            return;
        case ENOSPC:
            if (++mDirectNoSpace < kDirectNoSpaceLimit) {
                return;
            }
            break;
        default:
            break;
    }
    mDirectOff = true;
    char num[16];
    const char *name = ErrnoName(mFrameErrno, num, sizeof(num));
    DISPLAY_LOGE("the layer buffer was refused with %{public}s: the kernel cannot scan it out as it is, client "
                 "composition for every frame from the next one until the display is initialised again",
                 name);
    KernLog(mFd, "REDISP_HDI: direct scan-out off after %s", name);
}
#endif

int32_t RedispComposition::SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer)
{
    (void)layers;
    mCompLayers.clear();
    mClientLayer = &clientLayer;
#if REDISP_P7885_DIRECT_SCANOUT
    mPrepareVoid = false;
    /* after the pre-composition, which answered client composition for
     * every layer: the one layer scanned out as it stands is the device's */
    mDirectLayer = DirectCandidate(layers);
    if (mDirectLayer != nullptr) {
        mDirectLayer->SetDeviceSelect(COMPOSITION_DEVICE);
        mCompLayers.push_back(mDirectLayer);
        return DISPLAY_SUCCESS;
    }
#endif
    mCompLayers.push_back(&clientLayer);
    return DISPLAY_SUCCESS;
}

int32_t RedispComposition::Apply(bool modeSet)
{
    (void)modeSet;
    mApplyStatus = DISPLAY_FAILURE;
    /* left by a frame whose Commit() failed: not this frame's */
    DropPresentFence();

    /* released: the device closed the number; RedispDisplay::Commit() has
     * the one line per object, nothing here */
    if (mFd < 0) {
        return DISPLAY_FAILURE;
    }
#if REDISP_P7885_DIRECT_SCANOUT
    mFrameErrno = 0;
    mAppliedDirect = false;
    /* prepared for a layer that is gone: no buffer is this frame's */
    if (mPrepareVoid) {
        return DISPLAY_FAILURE;
    }
    /* the buffer this frame shows: the one layer's, or the client's */
    HdiLayer *source = (mDirectLayer != nullptr) ? mDirectLayer : mClientLayer;
#else
    /* another name for the member, so that this build stays the code it
     * was before the direct path existed */
    HdiLayer *&source = mClientLayer;
#endif
    if (source == nullptr) {
        return DISPLAY_FAILURE;
    }

    HdiLayerBuffer *buffer = source->GetCurrentBuffer();
    if (buffer == nullptr) {
        return DISPLAY_FAILURE;
    }

    /* Import has no input fence. Wait on the layer's borrowed fd here. */
    constexpr int kAcquireFenceTimeoutMs = 3000;
    int acquire = source->GetAcquireFenceFd();
    if (acquire >= 0 && sync_wait(acquire, kAcquireFenceTimeoutMs) < 0) {
        int err = errno;
        DISPLAY_LOGE("acquire fence %{public}d %{public}s (errno %{public}d), skipping import",
                     acquire, err == ETIME ? "timed out" : "wait failed", err);
        return DISPLAY_FAILURE;
    }

    int32_t ret = ImportAndFlip(buffer);
    if (ret != DISPLAY_SUCCESS) {
#if REDISP_P7885_DIRECT_SCANOUT
        if (source == mDirectLayer) {
            DirectRefused();
        }
#endif
        return ret;
    }
#if REDISP_P7885_DIRECT_SCANOUT
    /* The import is acknowledged at a frame start: the buffer this layer
     * showed before is no longer read, so no release fence is owed below. */
    mAppliedDirect = (source == mDirectLayer);
#endif

    for (auto layer : mCompLayers) {
        if (layer != nullptr) {
            layer->SetReleaseFence(-1);
        }
    }

    mApplyStatus = DISPLAY_SUCCESS;
    return DISPLAY_SUCCESS;
}

int32_t RedispComposition::TakeApplyStatus()
{
    int32_t st = mApplyStatus;

    mApplyStatus = DISPLAY_FAILURE;
    return st;
}

/*
 * True the first time a refused fd is seen, false while it stays among
 * the last eight refused: a client rotating a few refused buffers would
 * otherwise log every frame.  A refused buffer behind a recycled fd
 * number gets no line of its own; the ring only meters the log, it
 * never decides what is imported.
 */
bool RedispComposition::RefusedIsNew(int32_t dmabufFd)
{
    for (int32_t fd : mRefusedFds) {
        if (fd == dmabufFd) {
            return false;
        }
    }
    mRefusedFds[mRefusedNext] = dmabufFd;
    mRefusedNext = (mRefusedNext + 1) % kRefusedFds;
    return true;
}

/*
 * One client submission: the layout guard, the import, the flip.  The
 * guard refuses before the ioctl what the kernel could not scan out as
 * meant or would refuse as -ENOSPC for size: an unknown pixel format, a
 * padded stride, a buffer shorter than the bytes the import reads.  The
 * kernel's errno is read the instant the import fails and classified by
 * ImportRefused(): ENOSYS latches this instance as offering no imports
 * (no further ioctl until the display is initialised again), ENOSPC past
 * the guard is capacity or an extent the kernel measured (the guard's
 * size is the handle's word), counted and left to the client's next
 * submission, every other errno is counted and named the same way; no
 * retry or backoff here.  A failed frame flips nothing, releases nothing
 * and sets no release fence here; whether the glass still shows the
 * previous frame is certain for ENOSPC (refused before any register
 * word) and not for an errno the kernel answers after programming the
 * layer (ETIMEDOUT is the latch wait), which the lines say.
 * RedispDisplay::Commit() reports the failure.
 */
int32_t RedispComposition::ImportAndFlip(HdiLayerBuffer *buffer)
{
    int dmabufFd = buffer->GetFb();
    int32_t fmt = buffer->GetFormat();
    int32_t w = buffer->GetWidth();
    int32_t h = buffer->GetHeight();
    int32_t have = buffer->mHandle.size;

    if (dmabufFd < 0) {
        return DISPLAY_FAILURE;
    }

    if (mImportSupport == 0) {
        /* latched on ENOSYS: no ioctl, one reminder per 4096 submissions turned away */
        mUnsupportedRefused++;
        if (mUnsupportedRefused % kUnsupportedLogPeriod == 0) {
            DISPLAY_LOGE("%{public}u submissions turned away since the kernel answered ENOSYS: imports stay "
                         "unavailable until the display is initialised again, the previous frame stays",
                         mUnsupportedRefused);
        }
        return DISPLAY_FAILURE;
    }

    /*
     * Every submission is validated and imported.  The layer dups and
     * closes its fd, so the same number can name another buffer, or the
     * same buffer under another layout, the next frame; a repeat of a
     * buffer the kernel has mapped is a cache hit there (the cache is
     * keyed by the dma_buf, not the fd), so importing every frame costs
     * no re-attach or IOMMU map, and the previous buffer is never released
     * here: the cache is emptied when the kernel tears the display down or
     * on the destructor's RELEASE.  A buffer whose stride is padded past
     * the tight pitch would scan out skewed (the import carries no pitch,
     * the kernel reads the rows width pixels apart), a pixel format this
     * glue cannot name would scan out as whatever it was called, and a
     * buffer shorter than the bytes the import reads would come back from
     * the kernel as -ENOSPC, the answer a full table or retire list gives
     * too: all three are refused before the ioctl and keep the previous
     * frame on the glass, one log line per fd while it stays among the
     * last eight refused.  A handle carrying no size (0) is left to the
     * kernel.
     */
    uint32_t fourcc = ToRedispImportFourcc(fmt);
    int32_t pitch = TightPitch(fourcc, w);
    int64_t need = TightSize(fourcc, w, h);
    const char *why = nullptr;
    char detail[64];
    if (fourcc == 0 || pitch == 0) {
        why = "unknown format";
    } else if (buffer->GetStride() != pitch) {
        snprintf(detail, sizeof(detail), "not the tight pitch %d", pitch);
        why = detail;
    } else if (have > 0 && have < need) {
        snprintf(detail, sizeof(detail), "short of the %lld bytes the import reads", static_cast<long long>(need));
        why = detail;
    }
    if (why != nullptr) {
        if (RefusedIsNew(dmabufFd)) {
            DISPLAY_LOGE("buffer fd %{public}d format %{public}d stride %{public}d size %{public}d of "
                         "%{public}dx%{public}d: %{public}s, refusing",
                         dmabufFd, fmt, buffer->GetStride(), have, w, h, why);
        }
        return DISPLAY_FAILURE;
    }

    RedispFbDmabufImport imp = {};
    imp.fd = dmabufFd;
    imp.format = fourcc;
    imp.width = static_cast<uint32_t>(w);
    imp.height = static_cast<uint32_t>(h);

    int ret = ioctl(mFd, REDISP_FB_IMPORT_DMABUF, &imp);
    /* read before any log line or relay, which are calls that may set errno */
    int err = (ret < 0) ? errno : 0;
    if (ret < 0) {
        return ImportRefused(err, dmabufFd, w, h, have, need);
    }
    mImported = true;
    mImportSupport = 1;
#if REDISP_P7885_DIRECT_SCANOUT
    /* the kernel took a buffer: a run of ENOSPC refusals ends here */
    mDirectNoSpace = 0;
#endif
    if (mRefusedRun != 0) {
        char num[16];
        const char *name = ErrnoName(mLastErrno, num, sizeof(num));

        DISPLAY_LOGI("import of fd %{public}d landed after %{public}u refused (the last with %{public}s)",
                     dmabufFd, mRefusedRun, name);
        KernLog(mFd, "REDISP_HDI: import landed after %u refused (the last with %s)", mRefusedRun, name);
        mRefusedRun = 0;
        mLastErrno = 0;
    }

#if REDISP_P7885_SINGLE_SUBMIT
    /* Import already submitted the primary and waited for layer update
     * done. Only the frame's fence is left to ask for. */
    if (mSingleSubmit) {
        if (mPresentSupport != 0) {
            AskPresentFence();
        }
        return DISPLAY_SUCCESS;
    }
#endif

    /*
     * Prefer REDISP_FB_PRESENT: same latch as FLIP/COMMIT plus a present
     * fence, which Commit() forwards so OH FPS tooling sees
     * hardware-referenced present times.  Older kernels answer
     * ENOTTY once; then this drops to the legacy path for good.
     */
    int32_t st = DISPLAY_NOT_SUPPORT;
    if (mPresentSupport != 0) {
        st = PresentFlip();
        if (st == DISPLAY_NOT_SUPPORT) {
            mPresentSupport = 0;
        }
    }
    if (st != DISPLAY_SUCCESS) {
        /* Legacy latch keeps frames flowing on any present failure
         * (old kernel, sepolicy denial, transient EBUSY), not just
         * the latched ENOTTY case -- no fence for this frame only. */
        int ret = ioctl(mFd, REDISP_FB_FLIP);
        if (ret < 0) {
            ret = ioctl(mFd, REDISP_FB_COMMIT);
        }
        st = (ret < 0) ? DISPLAY_FAILURE : DISPLAY_SUCCESS;
    }
    if (st != DISPLAY_SUCCESS) {
        return DISPLAY_FAILURE;
    }

    /* Per-second presented-frame rate, relayed to the kernel ring buffer. */
    static unsigned int sFrames = 0;
    static struct timespec sLast = {};
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (sLast.tv_sec == 0 && sLast.tv_nsec == 0) {
        sLast = now;
    }
    sFrames++;
    double elapsed = (now.tv_sec - sLast.tv_sec) +
                     (now.tv_nsec - sLast.tv_nsec) / 1e9;
    if (elapsed >= 1.0) {
        KernLog(mFd, "REDISP_HDI_FPS: %.1f fps (%u frames in %.2fs)",
                sFrames / elapsed, sFrames, elapsed);
        sFrames = 0;
        sLast = now;
    }

    return DISPLAY_SUCCESS;
}

/*
 * The import ioctl answered err: the frame is failed, nothing is flipped
 * or released here and nothing is retried; the client's next submission
 * is the retry.  ENOSYS (no frame-start source or import hook) is static
 * for the device instance and latches it, one line and one relay; the
 * next RedispComposition asks again.  Every other errno counts a run of
 * refusals, logged at the first, at each change of errno and every
 * kRefusedLogPeriod-th with the errno by name and relayed to the kernel
 * ring; the run is closed with one line when an import lands.  What a
 * line claims about the glass: ENOSPC is answered by redisp_import_add()
 * or redisp_scanout_prepare() before the backend writes a register word
 * (redisp_import.c, redisp_scanout.c), so the previous frame stays; the
 * guard's size is the handle's word and the kernel measures the dma-buf,
 * the mapping and the cached extent itself, so the line offers capacity
 * or extent.  Any other errno may come after the layer was programmed
 * (ETIMEDOUT is the latch wait; SPRD writes before it waits for the ack),
 * so the line says the frame is not confirmed and no more.
 */
int32_t RedispComposition::ImportRefused(int err, int32_t dmabufFd, int32_t w, int32_t h, int32_t have, int64_t need)
{
    char num[16];
    const char *name = ErrnoName(err, num, sizeof(num));

#if REDISP_P7885_DIRECT_SCANOUT
    mFrameErrno = err;
#endif
    if (err == ENOSYS) {
        mImportSupport = 0;
        mUnsupportedRefused = 0;
        DISPLAY_LOGE("import of fd %{public}d (%{public}dx%{public}d) refused with ENOSYS: this device offers no "
                     "imports (no frame-start source or import hook), none is asked again until the display is "
                     "initialised again, the previous frame stays",
                     dmabufFd, w, h);
        KernLog(mFd, "REDISP_HDI: import refused with ENOSYS, no imports until the display is initialised again");
        return DISPLAY_FAILURE;
    }

    /* the first refusal and a change of errno log at once, repeats are metered */
    bool first = (mRefusedRun == 0);
    bool changed = (err != mLastErrno);
    mRefusedRun++;
    mLastErrno = err;
    if (!first && !changed && mRefusedRun % kRefusedLogPeriod != 0) {
        return DISPLAY_FAILURE;
    }
    if (err == ENOSPC) {
        char said[48];
        if (have > 0) {
            snprintf(said, sizeof(said), "the handle said %d bytes", have);
        } else {
            snprintf(said, sizeof(said), "the handle carried no size");
        }
        DISPLAY_LOGE("import of fd %{public}d (%{public}dx%{public}d) refused with ENOSPC: capacity (the retire "
                     "list, the mapping table or the protected cache) or an extent the kernel measured short of "
                     "the %{public}lld bytes the import reads (%{public}s); refused before any register word, so "
                     "the previous frame stays, %{public}u refused in a row",
                     dmabufFd, w, h, static_cast<long long>(need), said, mRefusedRun);
    } else {
        DISPLAY_LOGE("import of fd %{public}d (%{public}dx%{public}d) refused with %{public}s: the frame is not "
                     "confirmed (the kernel may have programmed it before answering), nothing more is presented "
                     "or released here, %{public}u refused in a row",
                     dmabufFd, w, h, name, mRefusedRun);
    }
    KernLog(mFd, "REDISP_HDI: import refused with %s, %u refused in a row", name, mRefusedRun);
    return DISPLAY_FAILURE;
}

int32_t RedispComposition::PresentFlip()
{
    RedispFbPresent req = {};

    int ret = ioctl(mFd, REDISP_FB_PRESENT, &req);
    if (ret < 0 && errno != ENOTTY) {
        /* flip latch refused; retry through the commit_fb latch */
        req = {};
        req.flags = REDISP_PRESENT_FLAG_COMMIT_FB;
        ret = ioctl(mFd, REDISP_FB_PRESENT, &req);
    }
    if (ret < 0) {
        return (errno == ENOTTY) ? DISPLAY_NOT_SUPPORT : DISPLAY_FAILURE;
    }

    mPresentSupport = 1;
    mPresentFence = req.outFenceFd;
    mPresentSeq = req.seq;
    return DISPLAY_SUCCESS;
}

#if REDISP_P7885_SINGLE_SUBMIT
/*
 * The fence of the frame the import has just shown.  The kernel answers a
 * PRESENT right behind an import without a second update; the fence has
 * signalled then, with the time at which the display took the import's.
 * It is asked as a commit: if another process got its own request in
 * between, the display is updated once more, and a commit shows what it
 * shows already.
 *
 * The frame is on screen whatever the answer is.  A refusal costs it the
 * fence, so nothing is tried again or submitted instead, and the next
 * frame asks anew.  Refusals are logged as those of an import are.  ENOTTY
 * is no fault: the fences were switched off (redisp.present_fence=0), and
 * none is asked for until the display is initialised again.
 */
void RedispComposition::AskPresentFence()
{
    RedispFbPresent req = {};
    req.flags = REDISP_PRESENT_FLAG_COMMIT_FB;
    int err = (ioctl(mFd, REDISP_FB_PRESENT, &req) < 0) ? errno : 0;
    char num[16];

    if (err == ENOTTY) {
        mPresentSupport = 0;
        DISPLAY_LOGI("present fence refused with ENOTTY: switched off in the kernel, none is asked for until the "
                     "display is initialised again");
        KernLog(mFd, "REDISP_HDI: present fence refused with ENOTTY, none asked for until the display is "
                     "initialised again");
        return;
    }
    if (err == 0) {
        mPresentFence = req.outFenceFd;
        mPresentSeq = req.seq;
        if (mFenceRefused != 0) {
            const char *name = ErrnoName(mFenceErrno, num, sizeof(num));

            DISPLAY_LOGI("present fence given after %{public}u refused (the last with %{public}s)", mFenceRefused,
                         name);
            KernLog(mFd, "REDISP_HDI: present fence given after %u refused (the last with %s)", mFenceRefused, name);
            mFenceRefused = 0;
            mFenceErrno = 0;
        }
        return;
    }

    bool first = (mFenceRefused == 0);
    bool changed = (err != mFenceErrno);
    mFenceRefused++;
    mFenceErrno = err;
    if (!first && !changed && mFenceRefused % kRefusedLogPeriod != 0) {
        return;
    }
    const char *name = ErrnoName(err, num, sizeof(num));
    DISPLAY_LOGE("present fence refused with %{public}s: the frame is on screen and goes without one, "
                 "%{public}u refused in a row",
                 name, mFenceRefused);
    KernLog(mFd, "REDISP_HDI: present fence refused with %s, %u refused in a row", name, mFenceRefused);
}
#endif

void RedispComposition::DropPresentFence()
{
    if (mPresentFence >= 0) {
        close(mPresentFence);
        mPresentFence = -1;
    }
}

int RedispComposition::TakePresentFence()
{
    int fd = mPresentFence;

    mPresentFence = -1;
    return fd;
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
