/*
 * Copyright (c) 2023 Huawei Device Co., Ltd.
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

#include "display_buffer_vdi_impl.h"
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "cinttypes"
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "securec.h"
#include "display_log.h"
#include "allocator.h"
#include "allocator_manager.h"
#include "hdf_base.h"
#include "ipc_skeleton.h"
#include "v1_0/display_composer_type.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {
using namespace OHOS::HDI::Display::Composer::V1_0;
using namespace OHOS::HDI::Display::Buffer::V1_2;

namespace {
std::mutex g_metadataMutex;
std::unordered_map<int32_t, std::unordered_map<uint32_t, std::vector<uint8_t>>> g_metadataMap;

// Wukong100's direct-DMA DPU needs a single linear segment below 4 GiB.
// The graphics UID in vendor/revoview/wukong100/etc/passwd owns the client surface.
constexpr int32_t GRAPHICS_UID = 1003;
constexpr uint32_t PANEL_WIDTH = 1200;
constexpr uint32_t PANEL_HEIGHT = 1920;
constexpr uint32_t FRAME_STRIDE = PANEL_WIDTH * 4;
constexpr uint32_t FRAME_SIZE = FRAME_STRIDE * PANEL_HEIGHT;

bool IsRedispFramebuffer(uint32_t width, uint32_t height, uint32_t format, uint64_t usage)
{
    // Keep protected, media, custom-size and vendor allocation contracts with gralloc.
    constexpr uint64_t allowed = HBM_USE_MEM_FB | HBM_USE_MEM_DMA | HBM_USE_CPU_READ |
        HBM_USE_CPU_WRITE | HBM_USE_CPU_READ_OFTEN | HBM_USE_HW_RENDER | HBM_USE_HW_TEXTURE | HBM_USE_HW_COMPOSER;
    return width == PANEL_WIDTH && height == PANEL_HEIGHT && format == PIXEL_FMT_RGBA_8888 &&
        (usage & HBM_USE_MEM_FB) && !(usage & ~allowed);
}

// Preserve the Wukong100 Sprd handle for Vulkan. Its second descriptor and
// private integers belong to the vendor. Do not synthesize or rewrite them.
bool HasRedispNativeLayout(const BufferHandle& buffer)
{
    constexpr uint32_t SPRD_FDS = 2;
    constexpr uint32_t SPRD_INTS = 57;
    return IsRedispFramebuffer(buffer.width, buffer.height, buffer.format, buffer.usage) &&
        buffer.stride == FRAME_STRIDE && buffer.size == FRAME_SIZE &&
        buffer.reserveFds == SPRD_FDS && buffer.reserveInts == SPRD_INTS &&
        buffer.fd >= 0 && buffer.reserve[0] >= 0 && buffer.reserve[1] >= 0 &&
        buffer.reserve[1] != buffer.reserve[0] && buffer.reserve[1] != buffer.fd;
}

int32_t InstallRedispBacking(const BufferHandle& buffer, uint64_t usage)
{
    // SprdAllocator::InitBufferhandle exports a duplicate of each native
    // descriptor. Only its pixel descriptor aliases the public fd here.
    if (!HasRedispNativeLayout(buffer) || buffer.usage != usage || buffer.fd != buffer.reserve[0] ||
        buffer.virAddr != nullptr || buffer.phyAddr != 0) {
        DISPLAY_LOGE("Redisp CMA unsupported layout: stride %{public}d size %{public}d fds %{public}u ints %{public}u",
            buffer.stride, buffer.size, buffer.reserveFds, buffer.reserveInts);
        return DISPLAY_NOT_SUPPORT;
    }
    // DMA-BUF reports its size via SEEK_END. The attribute fd on this
    // product is a regular ashmem file. A zero SEEK_CUR leaves its position
    // unchanged and rejects a second DMA-BUF without requiring getattr.
    const off_t bytes = lseek(buffer.fd, 0, SEEK_END);
    if (bytes < 0 || lseek(buffer.reserve[1], 0, SEEK_CUR) < 0) {
        DISPLAY_LOGE("Redisp CMA native descriptor check failed, errno %{public}d", errno);
        return DISPLAY_FD_ERR;
    }
    if (bytes != FRAME_SIZE) {
        DISPLAY_LOGE("Redisp CMA incompatible native backing, bytes %{public}" PRId64, static_cast<int64_t>(bytes));
        return DISPLAY_NOT_SUPPORT;
    }
    int heap = open("/dev/dma_heap/dmabuf,cma", O_RDONLY | O_CLOEXEC);
    if (heap < 0) {
        DISPLAY_LOGE("Redisp CMA heap open failed, errno %{public}d", errno);
        return DISPLAY_FD_ERR;
    }

    struct dma_heap_allocation_data request = {};
    request.len = FRAME_SIZE;
    request.fd_flags = O_RDWR | O_CLOEXEC;
    int ret;
    do {
        ret = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &request);
    } while (ret < 0 && errno == EINTR);
    int error = errno;
    close(heap);
    if (ret < 0) {
        DISPLAY_LOGE("Redisp CMA allocation failed, errno %{public}d", error);
        return error == ENOMEM ? DISPLAY_NOMEM : DISPLAY_FAILURE;
    }

    // The handle is still private. Keep the descriptor number used as the
    // allocator's ownership key. Both the HDI fd and native plane zero now
    // name the same CMA buffer. No pixels or private metadata are copied.
    int fd = static_cast<int>(request.fd);
    do {
        ret = dup3(fd, buffer.fd, O_CLOEXEC);
    } while (ret < 0 && errno == EINTR);
    error = errno;
    close(fd);
    if (ret < 0) {
        DISPLAY_LOGE("Redisp CMA backing replacement failed, errno %{public}d", error);
        return DISPLAY_FD_ERR;
    }
    DISPLAY_LOGI("Redisp CMA native framebuffer, usage 0x%{public}" PRIx64, buffer.usage);
    return DISPLAY_SUCCESS;
}
} // namespace

void DumpSetMetadata(const BufferHandle& handle, uint32_t key, const std::vector<uint8_t>& value)
{
    std::string valueStr;
    for (size_t i = 0; i < value.size(); i++) {
        char tmp[4] = { 0 };
        if (sprintf_s(tmp, sizeof(tmp), "%02x ", value[i]) >= 0) {
            valueStr += tmp;
        }
    }
    DISPLAY_LOGI("SetMetadata fd=%{public}d key=%{public}u valueSize=%{public}zu value=[%{public}s]",
        handle.fd, key, value.size(), valueStr.c_str());
}

DisplayBufferVdiImpl::DisplayBufferVdiImpl()
{
    int ret = AllocatorManager::GetInstance().Init();
    if (ret != HDF_SUCCESS) {
        DISPLAY_LOGE("gbm construct failed");
    }
}

DisplayBufferVdiImpl::~DisplayBufferVdiImpl()
{
    AllocatorManager::GetInstance().DeInit();
}

int32_t DisplayBufferVdiImpl::AllocMem(const AllocInfo& info, BufferHandle*& handle) const
{
    if (!IsRedispFramebuffer(info.width, info.height, info.format, info.usage) ||
        (info.expectedSize != 0 && info.expectedSize != FRAME_SIZE) || IPCSkeleton::GetCallingUid() != GRAPHICS_UID) {
        return AllocatorManager::GetInstance().AllocMem(info, &handle);
    }

    handle = nullptr;
    BufferHandle *buffer = nullptr;
    auto& allocator = AllocatorManager::GetInstance();
    int32_t ret = allocator.AllocMem(info, &buffer);
    if (ret != DISPLAY_SUCCESS) {
        return ret;
    }
    if (buffer == nullptr) {
        return DISPLAY_FAILURE;
    }
    ret = InstallRedispBacking(*buffer, info.usage);
    if (ret != DISPLAY_SUCCESS) {
        allocator.FreeMem(buffer);
        return ret;
    }
    handle = buffer;
    return DISPLAY_SUCCESS;
}

void DisplayBufferVdiImpl::FreeMem(const BufferHandle& handle) const
{
    // The allocator callback and MapperService::FreeMem each transfer
    // ownership. HDI may give the mapper distinct fd and reserve[0] numbers.
    // SprdAllocator closes them correctly and releases its native wrapper.
    if (HasRedispNativeLayout(handle)) {
        {
            std::lock_guard<std::mutex> lock(g_metadataMutex);
            g_metadataMap.erase(handle.fd);
        }
        AllocatorManager::GetInstance().FreeMem(const_cast<BufferHandle *>(&handle));
        return;
    }
    size_t copySize = sizeof(BufferHandle) + sizeof(int32_t) * (handle.reserveFds + handle.reserveInts);
    BufferHandle *handleCopy = static_cast<BufferHandle *>(malloc(copySize));
    if (handleCopy == nullptr) {
        DISPLAY_LOGE("malloc handle copy failed");
        return;
    }
    errno_t ret = memcpy_s(handleCopy, copySize, &handle, copySize);
    if (ret != EOK) {
        DISPLAY_LOGE("copy handle failed");
        free(handleCopy);
        return;
    }
    AllocatorManager::GetInstance().FreeMem(handleCopy);
}

void* DisplayBufferVdiImpl::Mmap(const BufferHandle& handle) const
{
    return AllocatorManager::GetInstance().Mmap(const_cast<BufferHandle *>(&handle));
}

int32_t DisplayBufferVdiImpl::Unmap(const BufferHandle& handle) const
{
    return AllocatorManager::GetInstance().Unmap(const_cast<BufferHandle *>(&handle));
}

int32_t DisplayBufferVdiImpl::FlushCache(const BufferHandle& handle) const
{
    return AllocatorManager::GetInstance().FlushCache(const_cast<BufferHandle *>(&handle));
}

int32_t DisplayBufferVdiImpl::InvalidateCache(const BufferHandle& handle) const
{
    return AllocatorManager::GetInstance().InvalidateCache(const_cast<BufferHandle *>(&handle));
}

int32_t DisplayBufferVdiImpl::IsSupportedAlloc(const std::vector<VerifyAllocInfo>& infos,
    std::vector<bool>& supporteds) const
{
    return HDF_ERR_NOT_SUPPORT;
}

int32_t DisplayBufferVdiImpl::RegisterBuffer(const BufferHandle& handle)
{
    DISPLAY_LOGE("%s is not supported", __func__);
    return DISPLAY_NOT_SUPPORT;
}
int32_t DisplayBufferVdiImpl::SetMetadata(const BufferHandle& handle, uint32_t key, const std::vector<uint8_t>& value)
{
    DumpSetMetadata(handle, key, value);

    std::lock_guard<std::mutex> lock(g_metadataMutex);
    g_metadataMap[handle.fd][key] = value;
    return HDF_SUCCESS;
}
int32_t DisplayBufferVdiImpl::GetMetadata(const BufferHandle& handle, uint32_t key, std::vector<uint8_t>& value)
{
    std::lock_guard<std::mutex> lock(g_metadataMutex);
    auto iterFd = g_metadataMap.find(handle.fd);
    if (iterFd == g_metadataMap.end()) {
        return DISPLAY_PARAM_ERR;
    }
    auto iterKey = iterFd->second.find(key);
    if (iterKey == iterFd->second.end()) {
        return DISPLAY_PARAM_ERR;
    }
    value = iterKey->second;
    return HDF_SUCCESS;
}
int32_t DisplayBufferVdiImpl::ListMetadataKeys(const BufferHandle& handle, std::vector<uint32_t>& keys)
{
    std::lock_guard<std::mutex> lock(g_metadataMutex);
    auto iterFd = g_metadataMap.find(handle.fd);
    if (iterFd == g_metadataMap.end()) {
        return DISPLAY_PARAM_ERR;
    }
    keys.clear();
    for (auto& item : iterFd->second) {
        keys.push_back(item.first);
    }
    return HDF_SUCCESS;
}

int32_t DisplayBufferVdiImpl::EraseMetadataKey(const BufferHandle& handle, uint32_t key)
{
    std::lock_guard<std::mutex> lock(g_metadataMutex);
    auto iterFd = g_metadataMap.find(handle.fd);
    if (iterFd == g_metadataMap.end()) {
        return DISPLAY_PARAM_ERR;
    }
    iterFd->second.erase(key);
    return HDF_SUCCESS;
}

int32_t DisplayBufferVdiImpl::GetImageLayout(const BufferHandle& handle,
    Display::Buffer::V1_2::ImageLayout& layouts) const
{
    DISPLAY_LOGE("%s is not supported", __func__);
    return DISPLAY_NOT_SUPPORT;
}

extern "C" IDisplayBufferVdi* CreateDisplayBufferVdi()
{
    return new DisplayBufferVdiImpl();
}

extern "C" void DestroyDisplayBufferVdi(IDisplayBufferVdi* vdi)
{
    delete vdi;
}

extern "C" int32_t AllocMemVdi(const AllocInfo& info, BufferHandle*& handle)
{
    std::shared_ptr<IDisplayBufferVdi> hdiImpl = std::make_shared<DisplayBufferVdiImpl>();

    return hdiImpl->AllocMem(info, handle);
}
} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
