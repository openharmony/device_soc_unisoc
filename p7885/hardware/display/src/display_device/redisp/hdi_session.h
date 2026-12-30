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

#ifndef HDI_SESSION_H
#define HDI_SESSION_H
#include <unordered_map>
#include <vector>
#include <memory>
#include "hdi_device_interface.h"
#include "display_adapter_interface.h"
#include "hdi_display.h"
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace OHOS {
namespace HDI {
namespace DISPLAY {
class HdiSession {
public:
    /*
     * A hotplug registration made while the session never came up (the node
     * absent, or not yet handed to the composer's group, when the composer
     * started) discovers again at its turn, up to kDiscoveryAttempts times
     * kDiscoveryIntervalMs apart, on the caller's thread: 9.5 s at most
     * while the display stays away.  The stock composer service registers
     * once and retries nothing, and RenderService looks for its display
     * when that one call returns, so the wait is made here.
     */
    static constexpr unsigned kDiscoveryAttempts = 20;
    static constexpr unsigned kDiscoveryIntervalMs = 500;

    /*
     * Discovers the devices and their displays under mMutex; GetInstance()
     * calls it once.  No display discovered: the session stays down, the
     * devices are released outside mMutex (the redisp device closes
     * /dev/redisp0) with one error line, and DISPLAY_FAILURE is returned;
     * a later call discovers again, and a hotplug registration made while
     * the session never came up discovers by itself before it is decided
     * (see kDiscoveryAttempts; the composer service's registration is its
     * first contact after a discovery that found the node absent).  A call
     * while up changes nothing (one info line).  A call after DeInit()
     * recreates the devices and the displays with no callback of the
     * previous session left: the service registers again, as it does
     * after discovery.  This component has no uevent reader: a hotplug
     * event reaches the session through DoHotPlugCallback() alone.
     */
    int32_t Init();
    /*
     * The reverse of Init().  Admission closes first (under mMutex: a
     * registration from here on is refused, a delivery delivers nothing
     * and no turn is issued); the hotplug turns already issued and the
     * vsync callback registrations in flight are waited for on mTurn, the
     * lock released while they call the service's callbacks or wait on a
     * display (one info line when there is one to wait for; a turn that
     * comes up meanwhile finds the session down: a queued registration is
     * refused, a queued delivery delivers nothing); the devices, the
     * displays and the hotplug callbacks are then taken out of the session
     * under mMutex, so no hotplug callback of the service is in flight and
     * no registration is waiting on a display once this returns; every
     * device's DeInit() then runs outside it (the redisp device joins its
     * vsync worker and closes /dev/redisp0, and the callback that join
     * waits for may still dispatch through CallDisplayFunction, which
     * finds the lock free and no display); the worker's vsync callback is
     * cleared before the owners die, so no callback of the service
     * outlives this call.  From the vsync callback itself, or from a
     * hotplug callback (the drain would wait for the caller's own turn),
     * it is refused with one error line and changes nothing; idempotent
     * otherwise.  On a session that never came up it closes admission and
     * waits for the turns all the same, which ends the wait of a
     * registration for its display (the registration discovers no more
     * and is refused), and has nothing else to release.
     * The destructor calls it, so the exit of composer_host or
     * the unload of this library leaves no thread behind and no device
     * destructor runs on its own: the stock composer service has no call
     * for this, its exit only dlclose()s the VDI, and the destructor is
     * what drains when this library is unloaded with it (the vsync
     * worker singleton is built at library load, so this teardown
     * finds it alive).
     */
    void DeInit();
    ~HdiSession();
    /* the session, Init() run once by the first call */
    static HdiSession &GetInstance();
    /* the session as it is, no Init() run: GetInstance()'s first step, and
     * for a caller that must not start a session */
    static HdiSession &Instance();

    template<typename... Args>
    int32_t CallDisplayFunction(uint32_t devId, int32_t (HdiDisplay::*member)(Args...), Args... args)
    {
        DISPLAY_LOGD("device Id : %{public}d", devId);
        DISPLAY_CHK_RETURN((devId == INVALIDE_DISPLAY_ID), DISPLAY_FAILURE, DISPLAY_LOGE("invalid device id"));
        std::lock_guard<std::mutex> lock(mMutex);
        auto iter = mHdiDisplays.find(devId);
        DISPLAY_CHK_RETURN((iter == mHdiDisplays.end()), DISPLAY_FAILURE,
            DISPLAY_LOGE("can not find display %{public}d", devId));
        auto display = iter->second.get();
        DISPLAY_CHK_RETURN((display == nullptr), DISPLAY_FAILURE,
            DISPLAY_LOGE("display %{public}d is null", devId));
        return (display->*member)(std::forward<Args>(args)...);
    }

    template<typename... Args>
    int32_t CallLayerFunction(uint32_t devId, uint32_t layerId, int32_t (HdiLayer::*member)(Args...), Args... args)
    {
        DISPLAY_LOGD("device Id : %{public}d", devId);
        DISPLAY_CHK_RETURN((devId == INVALIDE_DISPLAY_ID), DISPLAY_FAILURE, DISPLAY_LOGE("invalid device id"));
        std::lock_guard<std::mutex> lock(mMutex);
        auto iter = mHdiDisplays.find(devId);
        DISPLAY_CHK_RETURN((iter == mHdiDisplays.end()), DISPLAY_FAILURE,
            DISPLAY_LOGE("can not find display %{public}d", devId));
        auto display = iter->second.get();
        DISPLAY_CHK_RETURN((display == nullptr), DISPLAY_FAILURE,
            DISPLAY_LOGE("display %{public}d is null", devId));
        auto layer = display->GetHdiLayer(layerId);
        DISPLAY_CHK_RETURN((layer == nullptr), DISPLAY_FAILURE,
            DISPLAY_LOGE("can not find the layer %{public}d", layerId));
        return (layer->*member)(std::forward<Args>(args)...);
    }

    /*
     * The hotplug entry points run as serialised turns.  A registration
     * or a delivery made from outside a hotplug callback takes a ticket
     * under mMutex and waits for the turns issued before it to end (one
     * info line when there is one to wait for), so every operation sees
     * the callbacks as the operations before it left them, in the order
     * the callers arrived: a delivery issued before a replacement delivers
     * the previous data, one issued after it the new data; a replacement
     * returns only once every earlier delivery and registration has made
     * its calls, and its own connected walk is made before a later change
     * of the same function (the previous data's last use comes before the
     * return, the return before the next data's first use); a callback
     * that blocks holds every later turn, not the replacement alone.  A
     * registration is admitted only while the session is up, checked under
     * mMutex at its turn: refused with DISPLAY_FAILURE and one error line
     * while down, nothing kept, whether it found the session down at once
     * or at the end of a wait (DeInit() closed admission meanwhile).  At
     * its turn a registration that finds a session that never came up
     * discovers again first, up to kDiscoveryAttempts times
     * kDiscoveryIntervalMs apart (one info line, and one error line when
     * the last attempt finds nothing), its turn held and mMutex released
     * between the attempts: a registration made meanwhile waits behind
     * that turn and is decided by what it left, and an Init() that brings
     * the session up or a DeInit() ends the wait at once.  One after
     * DeInit() is refused with its own error line and no discovery, an
     * explicit Init() restarting the session.  The session holds no
     * registration while it is down, so a refusal leaves none behind and
     * no callback follows one: a service that stored its client before the
     * call (the stock one does) is never called for a client that was
     * refused.  The callbacks are written at the registration's turn, a
     * function registered again replacing its data; the connected displays
     * are reported to the registrant alone, on the caller's thread, before
     * it returns.  From inside a hotplug callback, on its thread, a
     * registration or a delivery runs inline within the turn in progress
     * (no ticket: one would wait for that turn to end); a delivery's walk
     * re-reads each entry before its call and skips one the callback
     * before it replaced (its registration's inline walk told it with the
     * new data); from inside that inline walk's callback a further
     * registration or delivery is refused with one error line, so the
     * nesting is bounded.  A delivery while down delivers nothing.  The
     * callbacks run outside mMutex.
     */
    int32_t RegHotPlugCallback(HotPlugCallback callback, void *data);
    void DoHotPlugCallback(uint32_t devId, bool connect);

    /*
     * The vsync callback registration, the one display call that waits:
     * the display's registration waits for the call of the outgoing
     * callback in flight to end (the service drops that callback's data
     * once this returns), and that callback may dispatch through
     * CallDisplayFunction meanwhile (the service's disable of vsync from
     * inside it, through the VDI, which takes its own mutex first), so
     * the wait must hold neither the VDI's lock nor mMutex.  Admitted
     * while up only (refused while down with DISPLAY_FAILURE and one
     * error line, as a hotplug registration is), the display found and
     * the registration counted under mMutex, the display called outside
     * it: DeInit() waits for the registration before the display is
     * retired and the owners go.  No turn is taken: a vsync registration
     * does not touch the hotplug callbacks.  The VDI's
     * RegDisplayVBlankCallback calls this, without the VDI's lock, not
     * CallDisplayFunction.
     */
    int32_t RegDisplayVBlankCallback(uint32_t devId, VBlankCallback callback, void *data);

private:
    /* Init()'s work, under mMutex (held through lock): the lock is
     * released only while the devices of a discovery that found no display
     * are released, and held again on return */
    int32_t Discover(std::unique_lock<std::mutex> &lock);
    /* at the registration's turn, under mMutex (held through lock), the
     * session never up: discovers and waits in turn, the lock released for
     * each wait, until the session is up, DeInit() closed admission or the
     * last attempt found nothing; each discovery starts under the lock its
     * checks were made under, so none starts once admission is closed */
    void AwaitDisplay(std::unique_lock<std::mutex> &lock);
    /* under mMutex (held through lock, the session up): writes the
     * callback's entry and copies the displays, then releases the lock and
     * reports the connected displays to the registrant, its hotplug depth
     * raised around the calls */
    void Publish(std::unique_lock<std::mutex> &lock, HotPlugCallback callback, void *data);
    /* the callbacks' snapshot under mMutex (none while down), then the
     * calls on this thread, each entry re-read under mMutex before its
     * call and skipped once replaced, its hotplug depth raised around them */
    void Deliver(uint32_t devId, bool connect);
    /* under mMutex taken here: the callback is registered with this data,
     * so a walk's call of it with that data is still due */
    bool Holds(HotPlugCallback callback, void *data);
    /* under mMutex (held through lock): issues the next ticket and waits
     * on mTurn, the lock released, until it is the one served */
    void TakeTurn(std::unique_lock<std::mutex> &lock);
    /* the turn in progress ends: the next ticket is served and the waiters
     * on mTurn (the next turn, DeInit()) are woken */
    void EndTurn();

    std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> mHdiDisplays;
    std::vector<std::shared_ptr<HdiDeviceInterface>> mHdiDevices;
    std::unordered_map<HotPlugCallback, void *> mHotPlugCallBacks;
    /* the containers above are read and written under this; the devices'
     * DeInit() and the hotplug callbacks run outside it */
    std::mutex mMutex;
    /* under mMutex: Init() ran and no DeInit() since; the hotplug and
     * vsync registrations are admitted only while it holds */
    bool mUp = false;
    /* under mMutex: DeInit() closed admission and no Init() brought the
     * session up since; a registration is then refused with no discovery,
     * and one that was waiting for a display stops */
    bool mShutdown = false;
    /* under mMutex: the next ticket a turn takes (never reused) and the
     * ticket whose turn it is; equal when no turn is in progress or
     * waiting, which DeInit() waits for */
    uint64_t mNextTicket = 1;
    uint64_t mServing = 1;
    /* under mMutex: the vsync callback registrations between their
     * admission and their return, waited for by DeInit() */
    unsigned mVsyncRegistrations = 0;
    /* a turn ended, a vsync registration returned, the session came up or
     * admission closed: the next turn, DeInit() and a registration between
     * two discoveries wait on it */
    std::condition_variable mTurn;
};
} // namespace OHOS
} // namespace HDI
} // namespace DISPLAY

#endif // HDI_SESSION_H