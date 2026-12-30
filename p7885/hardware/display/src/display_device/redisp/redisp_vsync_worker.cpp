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

#include "redisp_vsync_worker.h"
#include <sys/ioctl.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <ctime>
#include "display_log.h"
#include "redisp_display.h"
#include "hdf_log.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

/*
 * Trivially destructible, so a device destructor may read it after the
 * singleton is gone (static objects die in the reverse order of their
 * construction); written by the constructor and the destructor only.
 */
static std::atomic<bool> gAlive{false};

/*
 * A failed REDISP_FB_WAIT_VSYNC with an errno that is neither the kernel's
 * bounded wait (ETIMEDOUT, EINTR) nor permanent for the fd (ENOSYS, ENODEV,
 * EBADF) is retried this many times, this far apart, before the thread
 * parks.  Such an errno is not expected from the driver; the retries
 * cover a transient failure.
 */
static constexpr unsigned WAIT_RETRY_MAX = 10;
static constexpr unsigned WAIT_RETRY_MS = 100;

RedispVsyncWorker::RedispVsyncWorker()
{
    gAlive = true;
}

RedispVsyncWorker::~RedispVsyncWorker()
{
    Stop();
    gAlive = false;
}

RedispVsyncWorker &RedispVsyncWorker::GetInstance()
{
    static RedispVsyncWorker instance;
    return instance;
}

bool RedispVsyncWorker::Alive()
{
    return gAlive.load();
}

bool RedispVsyncWorker::InCallback()
{
    if (!Alive()) {
        return false;
    }
    RedispVsyncWorker &worker = GetInstance();
    std::lock_guard<std::mutex> lg(worker.mMutex);
    return std::this_thread::get_id() == worker.mWorkerId;
}

/*
 * Constructed at library load, not at the first RedispDisplay::Init():
 * static objects are destroyed in the reverse order of their
 * construction, and HdiSession's static (whose devices call Stop()
 * through DeInit() from their destructors) is constructed before the
 * first display would construct this one, so a worker built on first use
 * would die first and the devices' teardown would run on a destroyed
 * object.  Built here, it outlives every device.
 */
[[maybe_unused]] static RedispVsyncWorker &gEagerWorker = RedispVsyncWorker::GetInstance();

/*
 * Bind the worker to the device behind fd and start its thread.  Every
 * RedispDisplay::Init() calls this: the same fd with the thread alive is
 * the same device and nothing is restarted; another fd (a display
 * initialised again in this process, the "until the display is
 * initialised again" of the import latch) stops and joins the old thread
 * first, so no joinable std::thread is ever replaced (its destructor
 * would std::terminate) and the state is rewritten under the mutex with
 * no thread reading it.  mCallBack is the consumer's, not the device's,
 * and stays.  From the worker's own thread (a consumer's callback) the
 * rebind is refused with one line, the join being a self-join there;
 * from a third thread while another one is stopping or rebinding the
 * worker it waits for that call's publication (mTransition, see Stop())
 * and then reads what was published: a wait that ended at the join would
 * let a second rebind find nothing to stop and start a thread the first
 * then overwrites unjoined.  A std::thread the system cannot
 * create throws
 * std::system_error, which the product's -fno-exceptions build turns into
 * an abort; the nullptr check below documents the limit, it is no
 * recovery.
 */
int32_t RedispVsyncWorker::Init(int fd)
{
    HDF_LOGI("enter, fd=%d", fd);
    if (fd < 0) {
        HDF_LOGE("invalid fd");
        return DISPLAY_FAILURE;
    }
    std::unique_lock<std::mutex> ul(mMutex);
    if (std::this_thread::get_id() == mWorkerId) {
        ul.unlock();
        HDF_LOGE("rebind to fd=%d from the vsync thread itself is refused", fd);
        return DISPLAY_FAILURE;
    }
    mJoined.wait(ul, [this]() { return !mTransition; });
    if (mThread != nullptr && mRunning && mFd == fd) {
        ul.unlock();
        HDF_LOGI("vsync worker already running on fd=%d", fd);
        return DISPLAY_SUCCESS;
    }
    /* held to the publication below: a second Stop() or Init() waits */
    mTransition = true;
    if (mThread != nullptr) {
        JoinThread(ul);
    }
    mFd = fd;
    mRunning = true;
    mUnavailable = false;
    /* the new device answers the present-info probe for itself */
    mInfoSupport = -1;
    /*
     * Start enabled.  A freshly (re)started composer_host must deliver
     * vsync callbacks as soon as RS registers its callback: if RS's
     * SetScreenVsyncEnabled(true) was sent to the previous instance (or
     * raced the restart), nothing re-sends it and RS starves waiting
     * for vsync.  With present fences on, RS self-heals through the
     * AddPresentFenceTime -> StartVSyncSampler resample path; with the
     * fence path off (ENOTTY latch) that loop is dormant, so the
     * default must not be "silent".  Callbacks stay gated on mCallBack
     * registration, RS ignores samples it did not ask for, and RS's
     * first explicit disable converges the state as usual.
     */
    mEnable = true;
    mThread = std::make_unique<std::thread>([this]() { WorkThread(); });
    if (mThread == nullptr) {
        mRunning = false;
        mTransition = false;
        ul.unlock();
        mJoined.notify_all();
        HDF_LOGE("failed to create vsync thread");
        return DISPLAY_FAILURE;
    }
    /*
     * The thread's identity until the thread clears it on its way out, set
     * under the lock the thread takes before it reads anything: a
     * callback, and a Stop() or rebind made from it, is on the worker's
     * thread from the first frame on.
     */
    mWorkerId = mThread->get_id();
    mTransition = false;
    ul.unlock();
    mJoined.notify_all();
    HDF_LOGI("vsync worker started");
    return DISPLAY_SUCCESS;
}

/*
 * From the worker's own thread (a consumer's callback stopping, rebinding
 * or tearing down) the join below would be of the calling thread,
 * std::system_error or an abort under -fno-exceptions: refused with one
 * line, nothing is stopped and the thread goes on.  The thread's identity
 * is mWorkerId, set by Init() when it created the thread and cleared by
 * the thread itself, under the lock, as its last act before it exits (see
 * WorkThread()): the handle is moved out for the join and so says
 * nothing during it, while a callback running under a join another
 * thread began is still on the worker's thread; a stop,
 * rebind or teardown granted there would start a second thread under a join
 * that then never returns, or close the number the joined thread waits
 * on.  mTransition is held from a Stop()'s or an Init()'s first
 * check to its publication, the join included; a second caller waits on
 * mJoined for the whole of it and then reads what was published.  A
 * Stop() that returned with the thread still running would let an Init()
 * or a close() overtake the join; a transition that ended at the join would
 * let a second Init() find nothing to stop and start a thread the first
 * then overwrites unjoined.
 */
bool RedispVsyncWorker::Stop()
{
    std::unique_lock<std::mutex> ul(mMutex);
    if (std::this_thread::get_id() == mWorkerId) {
        int fd = mFd;
        ul.unlock();
        HDF_LOGE("Stop() from the vsync thread itself is refused (fd=%d): the worker would join itself", fd);
        return false;
    }
    mJoined.wait(ul, [this]() { return !mTransition; });
    if (mThread == nullptr) {
        return true;
    }
    mTransition = true;
    JoinThread(ul);
    mTransition = false;
    ul.unlock();
    mJoined.notify_all();
    return true;
}

/*
 * The join, under the transition the caller holds, ul locked on entry and
 * on return: the running flag is dropped and the handle taken under the
 * lock, the lock is released for the join (the thread's last iteration
 * takes it, and a callback it is in may log, or stop and be refused) and
 * taken again after it.  The "stopping" line marks the window; without
 * its "stopped" twin it names a join that hangs on a callback that does
 * not return.  Both lines are logged with the lock released.
 */
void RedispVsyncWorker::JoinThread(std::unique_lock<std::mutex> &ul)
{
    int fd = mFd;
    mRunning = false;
    std::unique_ptr<std::thread> thread = std::move(mThread);
    ul.unlock();
    mCondition.notify_one();
    HDF_LOGI("vsync worker stopping, fd=%d: joining its thread", fd);
    thread->join();
    HDF_LOGI("vsync worker stopped, fd=%d", fd);
    ul.lock();
}

void RedispVsyncWorker::EnableVsync(bool enable)
{
    {
        std::lock_guard<std::mutex> lg(mMutex);
        mEnable = enable;
    }
    mCondition.notify_one();
}

void RedispVsyncWorker::ReqesterVBlankCb(std::shared_ptr<VsyncCallBack> &cb)
{
    std::unique_lock<std::mutex> ul(mMutex);
    mCallBack = cb;
    /*
     * The thread may be inside the previous callback with the consumer's
     * data (the composer service drops its previous callback object once
     * this returns): wait for that call to end.  mInvoking is set in the
     * critical section where the thread copies the callback, so no call
     * of the previous one can start after the swap above; it is false
     * whenever no call runs (vsync disabled, no frame start), so nothing
     * is awaited then.  A call from inside the callback is that invocation
     * itself and must not wait.
     */
    if (std::this_thread::get_id() != mWorkerId) {
        mIdle.wait(ul, [this]() { return !mInvoking; });
    }
}

bool RedispVsyncWorker::WaitSignalAndCheckRunning()
{
    std::unique_lock<std::mutex> ul(mMutex);
    mCondition.wait(ul, [this]() { return ((mEnable && !mUnavailable) || !mRunning); });
    return mRunning;
}

/*
 * One failed REDISP_FB_WAIT_VSYNC, sorted by errno.
 * ETIMEDOUT and EINTR are the kernel's bounded wait with no frame
 * start (the panel idle) or a signal: the thread waits again at once, no
 * line, the kernel paces it.  ENOSYS (no vsync capability), ENODEV (the
 * vsync source gone, cleared only by the driver's unbind) and EBADF (the
 * number closed under the thread) are permanent for this fd: one line, and
 * the thread parks on mCondition until Stop() or a rebind.  Anything else
 * is retried WAIT_RETRY_MAX times, WAIT_RETRY_MS apart (Stop() ends the
 * pause), one line at the first failure and one when the retries run out,
 * after which the thread parks as above; a landed wait resets the count,
 * so every episode is metered on its own.  errno is an argument because a
 * log line may overwrite it.
 */
void RedispVsyncWorker::WaitFailed(int err, unsigned &retries)
{
    if (err == ETIMEDOUT || err == EINTR) {
        return;
    }
    bool permanent = (err == ENOSYS || err == ENODEV || err == EBADF);
    if (!permanent && retries < WAIT_RETRY_MAX) {
        if (retries == 0) {
            HDF_LOGE("vsync wait on fd=%d failed: %s (errno=%d); retrying every %u ms, up to %u times",
                     mFd, strerror(err), err, WAIT_RETRY_MS, WAIT_RETRY_MAX);
        }
        retries++;
        std::unique_lock<std::mutex> ul(mMutex);
        mCondition.wait_for(ul, std::chrono::milliseconds(WAIT_RETRY_MS), [this]() { return !mRunning; });
        return;
    }
    if (permanent) {
        HDF_LOGE("vsync wait on fd=%d failed: %s (errno=%d); the frame source is unavailable, "
                 "the worker waits for Stop() or a rebind", mFd, strerror(err), err);
    } else {
        HDF_LOGE("vsync wait on fd=%d still fails after %u retries: %s (errno=%d); the frame source is "
                 "unavailable, the worker waits for Stop() or a rebind", mFd, retries, strerror(err), err);
    }
    std::lock_guard<std::mutex> lg(mMutex);
    mUnavailable = true;
}

void RedispVsyncWorker::WorkThread()
{
    HDF_LOGI("vsync thread started");
    unsigned int seq = 0;
    /* consecutive failed waits of the retried class, see WaitFailed() */
    unsigned retries = 0;

    while (WaitSignalAndCheckRunning()) {
        int ret = ioctl(mFd, REDISP_FB_WAIT_VSYNC);
        if (ret < 0) {
            WaitFailed(errno, retries);
            continue;
        }
        retries = 0;
        seq++;
        uint64_t ns = 0;

        /* Prefer the kernel frame-start timestamp so vsync callbacks
         * line up with the present fences returned by Commit(). */
        if (mInfoSupport != 0) {
            RedispFbPresentInfo info = {};
            if (ioctl(mFd, REDISP_FB_GET_PRESENT_INFO, &info) == 0 &&
                info.lastTimestampNs != 0) {
                mInfoSupport = 1;
                ns = info.lastTimestampNs;
            } else if (errno == ENOTTY) {
                mInfoSupport = 0;
            }
        }
        if (ns == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ns = (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
        }

        std::shared_ptr<VsyncCallBack> cb;
        {
            std::lock_guard<std::mutex> lg(mMutex);
            cb = mCallBack;
            mInvoking = (cb != nullptr);
        }
        /* outside the lock: the consumer may disable vsync from inside */
        if (cb != nullptr) {
            cb->Vsync(seq, ns);
            {
                std::lock_guard<std::mutex> lg(mMutex);
                mInvoking = false;
            }
            mIdle.notify_all();
        }
    }
    /*
     * The identity ends here, by the thread, before its exit: the C library
     * may hand a joined thread's descriptor, and with it its
     * std::thread::id, to the next thread created (glibc's does), so a
     * joiner's reset after the join left a window in which that thread was
     * refused as the worker itself.
     */
    std::lock_guard<std::mutex> lg(mMutex);
    mWorkerId = std::thread::id();
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
