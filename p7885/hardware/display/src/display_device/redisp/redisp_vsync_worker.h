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

#ifndef REDISP_VSYNC_WORKER_H
#define REDISP_VSYNC_WORKER_H

#include <memory>
#include <mutex>
#include <thread>
#include <condition_variable>
#include "hdi_display.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

class RedispVsyncWorker {
public:
    static RedispVsyncWorker &GetInstance();
    /*
     * True from the singleton's construction (at library load, see the
     * .cpp) to its destruction: a RedispDevice destroyed at static
     * destruction calls Stop() only while this holds.
     */
    static bool Alive();
    /*
     * True on the worker's own thread, from Init()'s creation of it to the
     * thread's own clearing of its identity, its last act before it exits:
     * the caller is inside a consumer's callback (or is the thread between
     * its last callback and that act), where Stop(), Init() and the
     * device's DeInit() are refused.  The session's DeInit() asks before it
     * relinquishes anything: a teardown begun there would drop
     * the device's owner while the device's own refusal keeps the fd open,
     * with nobody left to close it.  False once the singleton is gone.
     */
    static bool InCallback();

    int32_t Init(int fd);
    void EnableVsync(bool enable);
    /*
     * The consumer's callback: a null cb clears it.  It is kept across an
     * Init() on another fd (the consumer, not the device, owns it), so the
     * consumer registers again or clears before its data dies.  The call
     * returns only when no invocation of the previous callback is still
     * running (the thread may be inside Vsync() with that data), so the
     * data may go the moment this returns; a call made from inside the
     * callback does not wait for itself.  Nothing is awaited while vsync
     * is disabled or no frame start arrives.
     */
    void ReqesterVBlankCb(std::shared_ptr<VsyncCallBack> &cb);
    /*
     * Stops and joins the thread when one runs: after it no callback is
     * invoked and nothing waits on the fd.  Init() before a rebind, the
     * device's DeInit() before it closes the fd, the destructor.  False,
     * with one error line and nothing stopped, from the worker's own thread
     * (a consumer's callback stopping, rebinding or tearing down, also
     * while another thread is stopping or rebinding it): the thread cannot
     * join itself.  True otherwise, also when nothing ran; a second caller
     * during another thread's Stop() or Init() waits for that call's
     * publication and then acts on what it published.
     */
    bool Stop();
    ~RedispVsyncWorker();

private:
    RedispVsyncWorker();
    void WorkThread();
    bool WaitSignalAndCheckRunning();
    void WaitFailed(int err, unsigned &retries);
    /*
     * Ends and joins the thread under the transition the caller holds, ul
     * locked on entry and on return, released around the join.  Logs
     * "stopping" and "stopped".
     */
    void JoinThread(std::unique_lock<std::mutex> &ul);

    int mFd = -1;
    std::unique_ptr<std::thread> mThread;
    bool mEnable = false;
    bool mRunning = false;
    /*
     * under mMutex: set by the thread once the frame source is unavailable
     * for this fd (REDISP_FB_WAIT_VSYNC answered ENOSYS, ENODEV or EBADF, or
     * another errno outlasted the retries), cleared by Init() with the fresh
     * state; the thread then sleeps on mCondition until Stop() or a rebind,
     * an enable alone does not wake it
     */
    bool mUnavailable = false;
    std::mutex mMutex;
    std::condition_variable mCondition;
    /* under mMutex; the thread copies it before each call */
    std::shared_ptr<VsyncCallBack> mCallBack;
    /* under mMutex: true from the thread's copy to the return of Vsync() */
    bool mInvoking = false;
    /* under mMutex: the thread's id from Init()'s creation of it to the
     * thread's own clearing of it, its last act before it exits (the handle
     * is moved out for the join, this is not), so a Stop(), Init() or
     * ReqesterVBlankCb() from inside the callback knows it is on the
     * worker's thread throughout; cleared by the thread and not by the
     * joiner after the join, because the next thread created may carry the
     * joined thread's id */
    std::thread::id mWorkerId;
    /* under mMutex: a Stop() or an Init() is between its first check and
     * its publication (the join, then the new state or none); a second
     * caller waits on mJoined until this drops, so no call reads a state
     * another is halfway through rewriting */
    bool mTransition = false;
    std::condition_variable mJoined;
    /* signalled when mInvoking drops */
    std::condition_variable mIdle;
    /* -1 unknown, 0 kernel lacks REDISP_FB_GET_PRESENT_INFO, 1 supported */
    int mInfoSupport = -1;
};

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS

#endif // REDISP_VSYNC_WORKER_H
