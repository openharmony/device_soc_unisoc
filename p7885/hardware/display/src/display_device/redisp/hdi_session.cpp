/*
 * Copyright (c) 2021 Huawei Device Co., Ltd.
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

/* The session header beside this file, by quotes: this source and
 * its header are in src/display_device/redisp, and the vendor's own
 * hdi_session.h stays in the include path.
 */
#include "hdi_session.h"
#include <cerrno>
#include <chrono>
#include <mutex>
#include "display_adapter_interface.h"
#include "hdf_trace.h"
#include "redisp_vsync_worker.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {
/* the hotplug callbacks running on this thread: a DeInit() made from inside
 * one would wait for the caller's own turn to end; a registration or a
 * delivery made from inside one runs within that turn (a ticket would wait
 * for its end too), and from inside such an inline walk's callback either
 * is refused, so the nesting is bounded */
static thread_local unsigned gHotplugDepth = 0;

HdiSession &HdiSession::Instance()
{
    static HdiSession instance;
    return instance;
}

HdiSession &HdiSession::GetInstance()
{
    HdiSession &instance = Instance();
    static std::once_flag once;
    std::call_once(once, [&]() { instance.Init(); });
    return instance;
}

int32_t HdiSession::Init()
{
    std::unique_lock<std::mutex> lock(mMutex);
    return Discover(lock);
}

int32_t HdiSession::Discover(std::unique_lock<std::mutex> &lock)
{
    DISPLAY_LOGD();
    if (mUp) {
        DISPLAY_LOGI("Init() while the session is up changes nothing");
        return DISPLAY_SUCCESS;
    }
    mHdiDevices = HdiDeviceInterface::DiscoveryDevice();
    DISPLAY_LOGD("devices size %{public}zd", mHdiDevices.size());
    mHdiDisplays.clear();
    for (auto device : mHdiDevices) {
        auto displays = device->DiscoveryDisplay();
        mHdiDisplays.insert(displays.begin(), displays.end());
    }
    if (!mHdiDisplays.empty()) {
        mUp = true;
        mShutdown = false;
        /* a registration between two discoveries is served by this one */
        mTurn.notify_all();
        return DISPLAY_SUCCESS;
    }
    DISPLAY_LOGE("no display discovered: the session stays down, "
        "the devices are released and Init() may be retried");
    std::vector<std::shared_ptr<HdiDeviceInterface>> devices;
    devices.swap(mHdiDevices);
    /* outside mMutex, as DeInit() runs them: the redisp device closes the
     * node, so the next discovery opens it again */
    lock.unlock();
    for (auto &device : devices) {
        if (device != nullptr) {
            device->DeInit();
        }
    }
    devices.clear();
    lock.lock();
    return DISPLAY_FAILURE;
}

HdiSession::~HdiSession()
{
    DeInit();
}

void HdiSession::DeInit()
{
    DISPLAY_LOGD();
    if (RedispVsyncWorker::InCallback()) {
        DISPLAY_LOGE("DeInit() from the vsync callback is refused: the session stays up");
        return;
    }
    if (gHotplugDepth != 0) {
        DISPLAY_LOGE("DeInit() from a hotplug callback is refused: the session stays up");
        return;
    }
    std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> displays;
    std::vector<std::shared_ptr<HdiDeviceInterface>> devices;
    std::unordered_map<HotPlugCallback, void *> hotPlugCallBacks;
    bool wasUp = false;
    {
        std::unique_lock<std::mutex> lock(mMutex);
        if (mShutdown) {
            return;
        }
        /* admission closes here: a registration from now on is refused
         * before it takes a ticket, a delivery takes none and a vsync
         * registration is refused, so the turns issued and the vsync
         * registrations admitted are all there will be; a queued turn that
         * comes up meanwhile finds the session down, and a registration
         * between two discoveries is woken to find the same */
        wasUp = mUp;
        mUp = false;
        mShutdown = true;
        mTurn.notify_all();
        const uint64_t turns = mNextTicket - mServing;
        if (turns != 0 || mVsyncRegistrations != 0) {
            /* the turns are calling the service's callbacks on their
             * threads or waiting for the one before them, the vsync
             * registrations waiting on a display for the outgoing
             * callback's call to end: all of them release mMutex, so such
             * a callback may still dispatch through CallDisplayFunction,
             * and the containers go only once the last of them is done */
            DISPLAY_LOGI("DeInit() waits for %{public}u hotplug turn(s) and %{public}u vsync registration(s)"
                " in flight", static_cast<unsigned>(turns), mVsyncRegistrations);
        }
        mTurn.wait(lock, [this]() { return mServing == mNextTicket && mVsyncRegistrations == 0; });
        displays.swap(mHdiDisplays);
        devices.swap(mHdiDevices);
        hotPlugCallBacks.swap(mHotPlugCallBacks);
    }
    if (!wasUp) {
        /* never up: no device, no display and no callback was held, and a
         * discovery cannot bring any once admission is closed; the wait of
         * a registration for its display has ended above */
        return;
    }
    /* outside mMutex: the redisp device joins its vsync worker here, and
     * the callback that join waits for may dispatch through
     * CallDisplayFunction (the VDI's vsync enable), which has to find the
     * lock free and the display gone rather than wait for this join */
    for (auto &device : devices) {
        if (device != nullptr) {
            device->DeInit();
        }
    }
    /* the worker keeps the service's vsync callback across a device
     * rebind; the session is where the service's reference ends, so the
     * callback goes with the hotplug ones, after the join (a clear waits
     * for the invocation in flight, which a join in progress holds) */
    if (RedispVsyncWorker::Alive()) {
        std::shared_ptr<VsyncCallBack> none;
        RedispVsyncWorker::GetInstance().ReqesterVBlankCb(none);
    }
}

int32_t HdiSession::RegHotPlugCallback(HotPlugCallback callback, void *data)
{
    DISPLAY_CHK_RETURN((callback == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("the callback is nullptr"));
    if (gHotplugDepth >= 2) {
        DISPLAY_LOGE("a hotplug registration from inside a nested hotplug walk is refused: nothing is kept");
        return DISPLAY_FAILURE;
    }
    std::unique_lock<std::mutex> lock(mMutex);
    if (gHotplugDepth == 1) {
        /* from inside a hotplug callback, on its thread: within the turn in
         * progress, whose end a ticket would wait for */
        if (!mUp) {
            DISPLAY_LOGE("hotplug registration while the session is down is refused: nothing is kept");
            return DISPLAY_FAILURE;
        }
        Publish(lock, callback, data);
        return DISPLAY_SUCCESS;
    }
    if (mShutdown) {
        DISPLAY_LOGE("hotplug registration after shutdown is refused: nothing is kept; "
            "an explicit Init() restarts the session");
        return DISPLAY_FAILURE;
    }
    TakeTurn(lock);
    if (!mUp && !mShutdown) {
        /* the composer service's registration is its first contact after a
         * discovery that found no display (the node absent or not yet the
         * composer's at its start), and the stock service makes it once:
         * the display is waited for here, within the turn */
        AwaitDisplay(lock);
    }
    if (!mUp) {
        /* down at the end of the discoveries (no display in the bound) or
         * of a wait (DeInit() closed admission meanwhile) */
        DISPLAY_LOGE("hotplug registration while the session is down is refused: nothing is kept");
        lock.unlock();
        EndTurn();
        return DISPLAY_FAILURE;
    }
    Publish(lock, callback, data);
    EndTurn();
    return DISPLAY_SUCCESS;
}

void HdiSession::AwaitDisplay(std::unique_lock<std::mutex> &lock)
{
    DISPLAY_LOGI("the session never came up: the registration retries the discovery, up to %{public}u times"
        " %{public}u ms apart", kDiscoveryAttempts, kDiscoveryIntervalMs);
    for (unsigned attempt = 1; ; attempt++) {
        /* under the lock the checks were made under, so no discovery starts
         * once DeInit() closed admission; one that finds nothing releases
         * mMutex while it releases its devices, hence the checks after it */
        (void)Discover(lock);
        if (mUp || mShutdown) {
            return;
        }
        if (attempt == kDiscoveryAttempts) {
            DISPLAY_LOGE("no display after %{public}u discoveries: the registration gives up", attempt);
            return;
        }
        /* ended at once by an Init() that brought the session up and by
         * DeInit(); a registration made meanwhile waits for this turn */
        if (mTurn.wait_for(lock, std::chrono::milliseconds(kDiscoveryIntervalMs),
            [this]() { return mUp || mShutdown; })) {
            return;
        }
    }
}

void HdiSession::DoHotPlugCallback(uint32_t devId, bool connect)
{
    DISPLAY_LOGD();
    if (gHotplugDepth >= 2) {
        DISPLAY_LOGE("a hotplug delivery from inside a nested hotplug walk is refused: nothing is delivered");
        return;
    }
    if (gHotplugDepth == 1) {
        /* from inside a hotplug callback, on its thread: within the turn in
         * progress */
        Deliver(devId, connect);
        return;
    }
    {
        std::unique_lock<std::mutex> lock(mMutex);
        if (!mUp) {
            return;
        }
        TakeTurn(lock);
    }
    /* Deliver() finds the session down when DeInit() closed admission
     * during the wait: nothing is delivered, the turn ends */
    Deliver(devId, connect);
    EndTurn();
}

int32_t HdiSession::RegDisplayVBlankCallback(uint32_t devId, VBlankCallback callback, void *data)
{
    DISPLAY_LOGD("device Id : %{public}d", devId);
    DISPLAY_CHK_RETURN((devId == INVALIDE_DISPLAY_ID), DISPLAY_FAILURE, DISPLAY_LOGE("invalid device id"));
    std::shared_ptr<HdiDisplay> display;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mUp) {
            DISPLAY_LOGE("vsync callback registration while the session is down is refused: nothing is kept");
            return DISPLAY_FAILURE;
        }
        auto iter = mHdiDisplays.find(devId);
        DISPLAY_CHK_RETURN((iter == mHdiDisplays.end() || iter->second == nullptr), DISPLAY_FAILURE,
            DISPLAY_LOGE("can not find display %{public}d", devId));
        display = iter->second;
        mVsyncRegistrations++;
    }
    /* outside mMutex: the display's registration waits for the outgoing
     * callback's call to end, and that call may dispatch through
     * CallDisplayFunction */
    int32_t ret = display->RegDisplayVBlankCallback(callback, data);
    /* the copy goes before the wake: DeInit()'s containers stay the last
     * owners, so the display is destroyed on the teardown's thread, not
     * here */
    display.reset();
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mVsyncRegistrations--;
        /* DeInit() may be waiting for this one */
        mTurn.notify_all();
    }
    return ret;
}

bool HdiSession::Holds(HotPlugCallback callback, void *data)
{
    std::lock_guard<std::mutex> lock(mMutex);
    auto iter = mHotPlugCallBacks.find(callback);
    return iter != mHotPlugCallBacks.end() && iter->second == data;
}

void HdiSession::Publish(std::unique_lock<std::mutex> &lock, HotPlugCallback callback, void *data)
{
    /* a function registered again replaces its data: an emplace() kept the
     * first, and the service's restart was told of its displays with the
     * data of its previous life */
    if (mHotPlugCallBacks.find(callback) != mHotPlugCallBacks.end()) {
        DISPLAY_LOGI("the registration of a function already registered replaces its data");
    }
    mHotPlugCallBacks[callback] = data;
    std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> displays = mHdiDisplays;
    lock.unlock();
    /* the connected displays are reported to the registrant alone: the
     * other callbacks were told at their own registration and at every
     * event since.  The entry is re-read before each call, as a delivery's
     * walk does: a registrant that registers itself again from inside this
     * walk (inline, with the new data's own walk) is not told of the next
     * display with the data it replaced */
    gHotplugDepth++;
    for (auto displayMap : displays) {
        auto display = displayMap.second;
        if (!display->IsConnected()) {
            continue;
        }
        if (!Holds(callback, data)) {
            DISPLAY_LOGD("the registrant replaced its data from inside its walk: this display is skipped");
            continue;
        }
        callback(display->GetId(), true, data);
    }
    gHotplugDepth--;
}

void HdiSession::Deliver(uint32_t devId, bool connect)
{
    std::unordered_map<HotPlugCallback, void *> callbacks;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mUp) {
            return;
        }
        callbacks = mHotPlugCallBacks;
    }
    /* each entry is re-read before its call: a callback before it in this
     * walk may have registered the function again from inside (inline,
     * with the new data's own walk), and the entry as it was is then not
     * called */
    gHotplugDepth++;
    for (const auto &callback : callbacks) {
        if (!Holds(callback.first, callback.second)) {
            DISPLAY_LOGD("a hotplug callback replaced since this walk began is skipped");
            continue;
        }
        callback.first(devId, connect, callback.second);
    }
    gHotplugDepth--;
}

void HdiSession::TakeTurn(std::unique_lock<std::mutex> &lock)
{
    const uint64_t ticket = mNextTicket++;
    if (mServing != ticket) {
        DISPLAY_LOGI("a hotplug operation waits for %{public}u turn(s) before it",
            static_cast<unsigned>(ticket - mServing));
        mTurn.wait(lock, [this, ticket]() { return mServing == ticket; });
    }
}

void HdiSession::EndTurn()
{
    std::lock_guard<std::mutex> lock(mMutex);
    mServing++;
    /* the next turn and DeInit() wait on it */
    mTurn.notify_all();
}
} // OHOS
} // HDI
} // DISPLAY