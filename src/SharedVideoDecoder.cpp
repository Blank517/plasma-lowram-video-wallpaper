#include "SharedVideoDecoder.h"

#include <QDebug>
#include <QUrl>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cstring>
#include <unistd.h>

namespace {

std::mutex g_registryMutex;
std::unordered_map<QString, std::weak_ptr<SharedVideoDecoder>> g_registry;

QString normalizePath(const QString &input) {
    if (input.isEmpty()) {
        return {};
    }
    const QUrl url(input);
    if (url.isLocalFile()) {
        return url.toLocalFile();
    }
    return input;
}

enum AVPixelFormat getVulkanFormat(AVCodecContext *, const enum AVPixelFormat *pixFmts) {
    for (const enum AVPixelFormat *p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_VULKAN) {
            return *p;
        }
    }
    qWarning() << "[LowRamVideo] AV_PIX_FMT_VULKAN not offered by decoder; falling back";
    return pixFmts[0];
}

uint32_t findMemoryType(VkPhysicalDevice physDev, uint32_t typeBits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physDev, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

} // namespace

std::shared_ptr<SharedVideoDecoder> SharedVideoDecoder::acquire(const QString &filePath) {
    const QString norm = normalizePath(filePath);
    if (norm.isEmpty()) {
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(g_registryMutex);
    auto it = g_registry.find(norm);
    if (it != g_registry.end()) {
        if (auto existing = it->second.lock()) {
            qInfo() << "[LowRamVideo] Reusing shared decoder for" << norm;
            return existing;
        }
    }

    auto decoder = std::make_shared<SharedVideoDecoder>(norm);
    g_registry[norm] = decoder;
    qInfo() << "[LowRamVideo] Created new shared decoder for" << norm;
    return decoder;
}

SharedVideoDecoder::SharedVideoDecoder(const QString &normalizedPath)
    : m_filePath(normalizedPath) {
    if (!initDecoder()) {
        qWarning() << "[LowRamVideo] Failed to initialize Vulkan decoder for" << m_filePath;
        cleanupDecoder();
        return;
    }
    m_thread = std::thread(&SharedVideoDecoder::decodeLoop, this);
}

SharedVideoDecoder::~SharedVideoDecoder() {
    m_stop.store(true, std::memory_order_release);
    m_cv.notify_all();
    if (m_thread.joinable()) {
        m_thread.join();
    }
    cleanupDecoder();
    qInfo() << "[LowRamVideo] Destroyed shared decoder for" << m_filePath;
}

bool SharedVideoDecoder::initDecoder() {
    const QByteArray pathUtf8 = m_filePath.toUtf8();
    int ret = avformat_open_input(&m_fmtCtx, pathUtf8.constData(), nullptr, nullptr);
    if (ret < 0) {
        qWarning() << "[LowRamVideo] avformat_open_input failed:" << m_filePath;
        return false;
    }

    ret = avformat_find_stream_info(m_fmtCtx, nullptr);
    if (ret < 0) {
        qWarning() << "[LowRamVideo] avformat_find_stream_info failed";
        return false;
    }

    const AVCodec *codec = nullptr;
    m_videoStreamIdx = av_find_best_stream(m_fmtCtx, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (m_videoStreamIdx < 0 || !codec) {
        qWarning() << "[LowRamVideo] No video stream found";
        return false;
    }

    AVStream *stream = m_fmtCtx->streams[m_videoStreamIdx];
    AVRational fr = av_guess_frame_rate(m_fmtCtx, stream, nullptr);
    if (fr.num > 0 && fr.den > 0) {
        m_videoFps = av_q2d(fr);
    } else {
        m_videoFps = 60.0;
    }
    m_effectiveFps = m_videoFps;
    m_fullRange = (stream->codecpar->color_range == AVCOL_RANGE_JPEG);

    ret = av_hwdevice_ctx_create(&m_hwDeviceCtx, AV_HWDEVICE_TYPE_VULKAN, nullptr, nullptr, 0);
    if (ret < 0 || !m_hwDeviceCtx) {
        qWarning() << "[LowRamVideo] av_hwdevice_ctx_create(VULKAN) failed:" << ret;
        return false;
    }

    auto *hwDevCtx = reinterpret_cast<AVHWDeviceContext *>(m_hwDeviceCtx->data);
    auto *vkDevCtx = reinterpret_cast<AVVulkanDeviceContext *>(hwDevCtx->hwctx);
    m_vkInst = vkDevCtx->inst;
    m_vkPhysDev = vkDevCtx->phys_dev;
    m_vkDev = vkDevCtx->act_dev;

    bool foundQueue = false;
    for (int i = 0; i < vkDevCtx->nb_qf; ++i) {
        if (vkDevCtx->qf[i].flags & VK_QUEUE_GRAPHICS_BIT) {
            m_queueFamilyIdx = static_cast<uint32_t>(vkDevCtx->qf[i].idx);
            foundQueue = true;
            break;
        }
    }
    if (!foundQueue) {
        for (int i = 0; i < vkDevCtx->nb_qf; ++i) {
            if (vkDevCtx->qf[i].flags & VK_QUEUE_TRANSFER_BIT) {
                m_queueFamilyIdx = static_cast<uint32_t>(vkDevCtx->qf[i].idx);
                foundQueue = true;
                break;
            }
        }
    }
    if (!foundQueue) {
        qWarning() << "[LowRamVideo] No graphics/transfer Vulkan queue family found";
        return false;
    }

    vkGetDeviceQueue(m_vkDev, m_queueFamilyIdx, 0, &m_queue);
    m_vkGetMemoryFdKHR =
        reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(m_vkDev, "vkGetMemoryFdKHR"));
    if (!m_vkGetMemoryFdKHR) {
        qWarning() << "[LowRamVideo] vkGetMemoryFdKHR unavailable";
        return false;
    }

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = m_queueFamilyIdx;
    if (vkCreateCommandPool(m_vkDev, &poolInfo, nullptr, &m_cmdPool) != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkCreateCommandPool failed";
        return false;
    }

    VkCommandBufferAllocateInfo cmdInfo{};
    cmdInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdInfo.commandPool = m_cmdPool;
    cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdInfo.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(m_vkDev, &cmdInfo, &m_cmdBuf) != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkAllocateCommandBuffers failed";
        return false;
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(m_vkDev, &fenceInfo, nullptr, &m_copyFence) != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkCreateFence failed";
        return false;
    }

    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) {
        return false;
    }

    ret = avcodec_parameters_to_context(m_codecCtx, stream->codecpar);
    if (ret < 0) {
        return false;
    }

    m_codecCtx->hw_device_ctx = av_buffer_ref(m_hwDeviceCtx);
    m_codecCtx->get_format = getVulkanFormat;
    m_codecCtx->extra_hw_frames = 3;

    ret = avcodec_open2(m_codecCtx, codec, nullptr);
    if (ret < 0) {
        qWarning() << "[LowRamVideo] avcodec_open2 failed:" << ret;
        return false;
    }

    qInfo() << "[LowRamVideo] Initialized Vulkan Video decoder:" << codec->name
            << stream->codecpar->width << "x" << stream->codecpar->height
            << "@" << m_videoFps << "fps, fullRange=" << m_fullRange;
    return true;
}

void SharedVideoDecoder::cleanupDecoder() {
    freeSlots();

    if (m_vkDev) {
        if (m_stagingBuf) {
            vkDestroyBuffer(m_vkDev, m_stagingBuf, nullptr);
            m_stagingBuf = VK_NULL_HANDLE;
        }
        if (m_stagingMem) {
            vkFreeMemory(m_vkDev, m_stagingMem, nullptr);
            m_stagingMem = VK_NULL_HANDLE;
        }
        m_stagingSize = 0;

        if (m_copyFence) {
            vkDestroyFence(m_vkDev, m_copyFence, nullptr);
            m_copyFence = VK_NULL_HANDLE;
        }
        if (m_cmdPool) {
            vkDestroyCommandPool(m_vkDev, m_cmdPool, nullptr);
            m_cmdPool = VK_NULL_HANDLE;
            m_cmdBuf = VK_NULL_HANDLE;
        }
    }

    if (m_codecCtx) {
        avcodec_free_context(&m_codecCtx);
    }
    if (m_fmtCtx) {
        avformat_close_input(&m_fmtCtx);
    }
    if (m_hwDeviceCtx) {
        av_buffer_unref(&m_hwDeviceCtx);
    }

    m_vkInst = VK_NULL_HANDLE;
    m_vkPhysDev = VK_NULL_HANDLE;
    m_vkDev = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_vkGetMemoryFdKHR = nullptr;
}

bool SharedVideoDecoder::createExportableImage(int w, int h, VkFormat fmt,
                                               VkImage &outImg, VkDeviceMemory &outMem,
                                               VkDeviceSize &outSize) {
    VkExternalMemoryImageCreateInfo extImg{};
    extImg.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    extImg.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    VkImageCreateInfo imgInfo{};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.pNext = &extImg;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = fmt;
    imgInfo.extent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vkCreateImage(m_vkDev, &imgInfo, nullptr, &outImg) != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkCreateImage failed for" << w << "x" << h;
        return false;
    }

    VkMemoryRequirements memReq{};
    vkGetImageMemoryRequirements(m_vkDev, outImg, &memReq);
    const uint32_t memType =
        findMemoryType(m_vkPhysDev, memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memType == UINT32_MAX) {
        vkDestroyImage(m_vkDev, outImg, nullptr);
        outImg = VK_NULL_HANDLE;
        return false;
    }

    VkExportMemoryAllocateInfo exportAlloc{};
    exportAlloc.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exportAlloc.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    VkMemoryDedicatedAllocateInfo dedicatedAlloc{};
    dedicatedAlloc.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicatedAlloc.pNext = &exportAlloc;
    dedicatedAlloc.image = outImg;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &dedicatedAlloc;
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = memType;

    if (vkAllocateMemory(m_vkDev, &allocInfo, nullptr, &outMem) != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkAllocateMemory failed";
        vkDestroyImage(m_vkDev, outImg, nullptr);
        outImg = VK_NULL_HANDLE;
        return false;
    }

    if (vkBindImageMemory(m_vkDev, outImg, outMem, 0) != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkBindImageMemory failed";
        vkFreeMemory(m_vkDev, outMem, nullptr);
        vkDestroyImage(m_vkDev, outImg, nullptr);
        outMem = VK_NULL_HANDLE;
        outImg = VK_NULL_HANDLE;
        return false;
    }

    outSize = memReq.size;
    return true;
}

bool SharedVideoDecoder::allocateSlots(int width, int height, bool is10Bit) {
    if (m_slotsAllocated) {
        return true;
    }

    const VkFormat yFmt = is10Bit ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
    const VkFormat uvFmt = is10Bit ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM;

    for (auto &slot : m_slots) {
        std::lock_guard<std::mutex> lock(slot.mutex);
        if (!createExportableImage(width, height, yFmt, slot.yImg, slot.yMem, slot.yMemSize) ||
            !createExportableImage(width / 2, height / 2, uvFmt, slot.uvImg, slot.uvMem,
                                   slot.uvMemSize)) {
            return false;
        }
        slot.initialized = false;
    }

    m_width = width;
    m_height = height;
    m_is10Bit = is10Bit;
    m_slotsAllocated = true;
    qInfo() << "[LowRamVideo] Allocated 3 exportable Vulkan VRAM ring slots:" << width << "x"
            << height << "is10Bit=" << is10Bit;
    return true;
}

void SharedVideoDecoder::freeSlots() {
    if (!m_vkDev) {
        return;
    }
    vkDeviceWaitIdle(m_vkDev);

    for (auto &slot : m_slots) {
        std::lock_guard<std::mutex> lock(slot.mutex);
        if (slot.yImg) {
            vkDestroyImage(m_vkDev, slot.yImg, nullptr);
            slot.yImg = VK_NULL_HANDLE;
        }
        if (slot.yMem) {
            vkFreeMemory(m_vkDev, slot.yMem, nullptr);
            slot.yMem = VK_NULL_HANDLE;
        }
        if (slot.uvImg) {
            vkDestroyImage(m_vkDev, slot.uvImg, nullptr);
            slot.uvImg = VK_NULL_HANDLE;
        }
        if (slot.uvMem) {
            vkFreeMemory(m_vkDev, slot.uvMem, nullptr);
            slot.uvMem = VK_NULL_HANDLE;
        }
        slot.yMemSize = 0;
        slot.uvMemSize = 0;
        slot.initialized = false;
    }
    m_slotsAllocated = false;
}

bool SharedVideoDecoder::exportSlotFds(int slotIdx, int &yFd, uint64_t &yMemSize,
                                       int &uvFd, uint64_t &uvMemSize) {
    if (slotIdx < 0 || slotIdx >= kSlotCount || !m_slotsAllocated || !m_vkGetMemoryFdKHR) {
        return false;
    }

    VulkanSlot &slot = m_slots[slotIdx];
    std::lock_guard<std::mutex> lock(slot.mutex);

    VkMemoryGetFdInfoKHR infoY{};
    infoY.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    infoY.memory = slot.yMem;
    infoY.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    if (m_vkGetMemoryFdKHR(m_vkDev, &infoY, &yFd) != VK_SUCCESS) {
        return false;
    }

    VkMemoryGetFdInfoKHR infoUV{};
    infoUV.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    infoUV.memory = slot.uvMem;
    infoUV.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    if (m_vkGetMemoryFdKHR(m_vkDev, &infoUV, &uvFd) != VK_SUCCESS) {
        ::close(yFd);
        yFd = -1;
        return false;
    }

    yMemSize = static_cast<uint64_t>(slot.yMemSize);
    uvMemSize = static_cast<uint64_t>(slot.uvMemSize);
    return true;
}

bool SharedVideoDecoder::copyVkFrameToSlot(AVFrame *frame, int writeIdx) {
    auto *vkFrame = reinterpret_cast<AVVkFrame *>(frame->data[0]);
    auto *hwFrames = reinterpret_cast<AVHWFramesContext *>(frame->hw_frames_ctx->data);
    auto *vkFrames = reinterpret_cast<AVVulkanFramesContext *>(hwFrames->hwctx);
    auto *hwDevCtx = reinterpret_cast<AVHWDeviceContext *>(m_hwDeviceCtx->data);
    auto *vkDevCtx = reinterpret_cast<AVVulkanDeviceContext *>(hwDevCtx->hwctx);

    if (vkFrames->lock_frame) {
        vkFrames->lock_frame(hwFrames, vkFrame);
    }

    VulkanSlot &slot = m_slots[writeIdx];
    std::lock_guard<std::mutex> slotLock(slot.mutex);

    const bool separatePlanes = (vkFrame->img[1] != VK_NULL_HANDLE);

    vkResetCommandBuffer(m_cmdBuf, 0);
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(m_cmdBuf, &beginInfo);

    VkImageMemoryBarrier2 preBarriers[4]{};
    uint32_t preCount = 0;

    auto addSrcBarrier = [&](int planeIdx) {
        VkImageMemoryBarrier2 &b = preBarriers[preCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = vkFrame->access[planeIdx];
        b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.oldLayout = vkFrame->layout[planeIdx];
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = vkFrame->img[planeIdx];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    addSrcBarrier(0);
    if (separatePlanes) {
        addSrcBarrier(1);
    }

    auto addDstBarrier = [&](VkImage img) {
        VkImageMemoryBarrier2 &b = preBarriers[preCount++];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        b.srcAccessMask = 0;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.oldLayout =
            slot.initialized ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    addDstBarrier(slot.yImg);
    addDstBarrier(slot.uvImg);

    VkDependencyInfo preDep{};
    preDep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    preDep.imageMemoryBarrierCount = preCount;
    preDep.pImageMemoryBarriers = preBarriers;
    vkCmdPipelineBarrier2(m_cmdBuf, &preDep);

    VkImageCopy copyY{};
    copyY.srcSubresource = {
        separatePlanes ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    copyY.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copyY.extent = {static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height), 1};
    vkCmdCopyImage(m_cmdBuf, vkFrame->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.yImg,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyY);

    VkImageCopy copyUV{};
    copyUV.srcSubresource = {
        separatePlanes ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    copyUV.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copyUV.extent = {static_cast<uint32_t>(m_width / 2), static_cast<uint32_t>(m_height / 2), 1};
    vkCmdCopyImage(m_cmdBuf, separatePlanes ? vkFrame->img[1] : vkFrame->img[0],
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.uvImg,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copyUV);

    VkImageMemoryBarrier2 postBarriers[2]{};
    auto setPost = [&](int idx, VkImage img) {
        VkImageMemoryBarrier2 &b = postBarriers[idx];
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    setPost(0, slot.yImg);
    setPost(1, slot.uvImg);

    VkDependencyInfo postDep{};
    postDep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    postDep.imageMemoryBarrierCount = 2;
    postDep.pImageMemoryBarriers = postBarriers;
    vkCmdPipelineBarrier2(m_cmdBuf, &postDep);

    vkEndCommandBuffer(m_cmdBuf);

    VkSemaphoreSubmitInfo waitSems[2]{};
    VkSemaphoreSubmitInfo sigSems[2]{};
    uint32_t semCount = 0;
    auto addSem = [&](int idx) {
        if (!vkFrame->sem[idx]) {
            return;
        }
        waitSems[semCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitSems[semCount].semaphore = vkFrame->sem[idx];
        waitSems[semCount].value = vkFrame->sem_value[idx];
        waitSems[semCount].stageMask = VK_PIPELINE_STAGE_2_COPY_BIT;

        sigSems[semCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        sigSems[semCount].semaphore = vkFrame->sem[idx];
        sigSems[semCount].value = vkFrame->sem_value[idx] + 1;
        sigSems[semCount].stageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        ++semCount;
    };
    addSem(0);
    if (separatePlanes) {
        addSem(1);
    }

    VkCommandBufferSubmitInfo cmdSubmit{};
    cmdSubmit.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdSubmit.commandBuffer = m_cmdBuf;

    VkSubmitInfo2 submitInfo{};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    submitInfo.waitSemaphoreInfoCount = semCount;
    submitInfo.pWaitSemaphoreInfos = waitSems;
    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &cmdSubmit;
    submitInfo.signalSemaphoreInfoCount = semCount;
    submitInfo.pSignalSemaphoreInfos = sigSems;

    if (vkDevCtx->lock_queue) {
        vkDevCtx->lock_queue(hwDevCtx, m_queueFamilyIdx, 0);
    }
    vkResetFences(m_vkDev, 1, &m_copyFence);
    VkResult subRes = vkQueueSubmit2(m_queue, 1, &submitInfo, m_copyFence);
    if (vkDevCtx->unlock_queue) {
        vkDevCtx->unlock_queue(hwDevCtx, m_queueFamilyIdx, 0);
    }

    vkFrame->layout[0] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkFrame->access[0] = VK_ACCESS_2_TRANSFER_READ_BIT;
    if (vkFrame->sem[0]) {
        vkFrame->sem_value[0] += 1;
    }
    if (separatePlanes) {
        vkFrame->layout[1] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkFrame->access[1] = VK_ACCESS_2_TRANSFER_READ_BIT;
        if (vkFrame->sem[1]) {
            vkFrame->sem_value[1] += 1;
        }
    }

    if (vkFrames->unlock_frame) {
        vkFrames->unlock_frame(hwFrames, vkFrame);
    }

    if (subRes != VK_SUCCESS) {
        qWarning() << "[LowRamVideo] vkQueueSubmit2 failed:" << subRes;
        return false;
    }

    vkWaitForFences(m_vkDev, 1, &m_copyFence, VK_TRUE, UINT64_MAX);
    slot.initialized = true;
    return true;
}

void SharedVideoDecoder::registerConsumer(void *id, std::function<void()> onFrame) {
    std::lock_guard<std::mutex> lock(m_consumersMutex);
    m_consumers[id] = ConsumerEntry{std::move(onFrame), false, m_videoFps, {}};
    updateActiveSummaryLocked();
}

void SharedVideoDecoder::unregisterConsumer(void *id) {
    {
        std::lock_guard<std::mutex> lock(m_consumersMutex);
        m_consumers.erase(id);
        updateActiveSummaryLocked();
    }
    m_cv.notify_all();
}

void SharedVideoDecoder::setConsumerState(void *id, bool active, double targetFps) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_consumersMutex);
        const bool prevHasActive = m_hasActiveConsumer;
        auto it = m_consumers.find(id);
        if (it != m_consumers.end()) {
            it->second.active = active;
            it->second.targetFps = std::max(1.0, targetFps);
            if (active) {
                it->second.nextNotifyTime = std::chrono::steady_clock::now();
            }
        }
        updateActiveSummaryLocked();
        wake = m_hasActiveConsumer && !prevHasActive;
    }
    if (wake || m_fpsChanged.load(std::memory_order_acquire)) {
        m_cv.notify_all();
    }
}

void SharedVideoDecoder::updateActiveSummaryLocked() {
    bool anyActive = false;
    double maxTarget = 0.0;
    for (const auto &kv : m_consumers) {
        if (kv.second.active) {
            anyActive = true;
            maxTarget = std::max(maxTarget, kv.second.targetFps);
        }
    }
    m_hasActiveConsumer = anyActive;
    if (anyActive) {
        const double clamped = std::clamp(maxTarget, 1.0, m_videoFps);
        if (std::abs(clamped - m_effectiveFps) > 0.25) {
            m_effectiveFps = clamped;
            m_fpsChanged.store(true, std::memory_order_release);
        }
    }
}

void SharedVideoDecoder::notifyConsumers(bool forceAll,
                                         std::chrono::steady_clock::time_point now) {
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(m_consumersMutex);
        cbs.reserve(m_consumers.size());
        for (auto &kv : m_consumers) {
            ConsumerEntry &entry = kv.second;
            if (!entry.callback) {
                continue;
            }
            if (forceAll) {
                cbs.push_back(entry.callback);
                continue;
            }
            if (!entry.active) {
                continue;
            }
            if (entry.targetFps >= m_effectiveFps - 0.5 || now >= entry.nextNotifyTime) {
                const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<double>(1.0 / std::max(1.0, entry.targetFps)));
                entry.nextNotifyTime =
                    (entry.nextNotifyTime + period > now) ? (entry.nextNotifyTime + period) : (now + period);
                cbs.push_back(entry.callback);
            }
        }
    }
    for (const auto &cb : cbs) {
        cb();
    }
}

bool SharedVideoDecoder::copyLatestToCpu(uint64_t &outSerial, int &w, int &h, bool &is10Bit,
                                         bool &fullRange, std::vector<uint8_t> &yBuf,
                                         std::vector<uint8_t> &uvBuf) {
    const int idx = m_latestIdx.load(std::memory_order_acquire);
    if (idx < 0 || idx >= kSlotCount || !m_slotsAllocated) {
        return false;
    }

    VulkanSlot &slot = m_slots[idx];
    std::lock_guard<std::mutex> lock(slot.mutex);
    outSerial = m_latestSerial.load(std::memory_order_acquire);
    if (outSerial == 0 || !slot.yImg || !slot.uvImg) {
        return false;
    }

    w = m_width;
    h = m_height;
    is10Bit = m_is10Bit;
    fullRange = m_fullRange;

    const size_t elemBytes = is10Bit ? 2 : 1;
    const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * elemBytes;
    const size_t uvBytes = static_cast<size_t>(w) * static_cast<size_t>(h / 2) * elemBytes;
    const VkDeviceSize needed = static_cast<VkDeviceSize>(yBytes + uvBytes);

    if (m_stagingSize < needed) {
        if (m_stagingBuf) {
            vkDestroyBuffer(m_vkDev, m_stagingBuf, nullptr);
            m_stagingBuf = VK_NULL_HANDLE;
        }
        if (m_stagingMem) {
            vkFreeMemory(m_vkDev, m_stagingMem, nullptr);
            m_stagingMem = VK_NULL_HANDLE;
        }
        VkBufferCreateInfo bufInfo{};
        bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufInfo.size = needed;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(m_vkDev, &bufInfo, nullptr, &m_stagingBuf) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(m_vkDev, m_stagingBuf, &req);
        const uint32_t memType = findMemoryType(
            m_vkPhysDev, req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (memType == UINT32_MAX) {
            return false;
        }
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = memType;
        if (vkAllocateMemory(m_vkDev, &alloc, nullptr, &m_stagingMem) != VK_SUCCESS ||
            vkBindBufferMemory(m_vkDev, m_stagingBuf, m_stagingMem, 0) != VK_SUCCESS) {
            return false;
        }
        m_stagingSize = needed;
    }

    auto *hwDevCtx = reinterpret_cast<AVHWDeviceContext *>(m_hwDeviceCtx->data);
    auto *vkDevCtx = reinterpret_cast<AVVulkanDeviceContext *>(hwDevCtx->hwctx);

    vkResetCommandBuffer(m_cmdBuf, 0);
    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(m_cmdBuf, &beginInfo);

    VkImageMemoryBarrier2 pre[2]{};
    auto setB = [&](int i, VkImage img, VkImageLayout oldL, VkImageLayout newL,
                    VkPipelineStageFlags2 sStage, VkAccessFlags2 sAcc,
                    VkPipelineStageFlags2 dStage, VkAccessFlags2 dAcc) {
        pre[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        pre[i].srcStageMask = sStage;
        pre[i].srcAccessMask = sAcc;
        pre[i].dstStageMask = dStage;
        pre[i].dstAccessMask = dAcc;
        pre[i].oldLayout = oldL;
        pre[i].newLayout = newL;
        pre[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre[i].image = img;
        pre[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    setB(0, slot.yImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
         VK_ACCESS_2_TRANSFER_READ_BIT);
    setB(1, slot.uvImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT,
         VK_ACCESS_2_TRANSFER_READ_BIT);

    VkDependencyInfo dep1{};
    dep1.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep1.imageMemoryBarrierCount = 2;
    dep1.pImageMemoryBarriers = pre;
    vkCmdPipelineBarrier2(m_cmdBuf, &dep1);

    VkBufferImageCopy regY{};
    regY.bufferOffset = 0;
    regY.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    regY.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    vkCmdCopyImageToBuffer(m_cmdBuf, slot.yImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_stagingBuf,
                           1, &regY);

    VkBufferImageCopy regUV{};
    regUV.bufferOffset = yBytes;
    regUV.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    regUV.imageExtent = {static_cast<uint32_t>(w / 2), static_cast<uint32_t>(h / 2), 1};
    vkCmdCopyImageToBuffer(m_cmdBuf, slot.uvImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_stagingBuf,
                           1, &regUV);

    setB(0, slot.yImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
         VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
    setB(1, slot.uvImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
         VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
    vkCmdPipelineBarrier2(m_cmdBuf, &dep1);
    vkEndCommandBuffer(m_cmdBuf);

    VkCommandBufferSubmitInfo cmdS{};
    cmdS.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
    cmdS.commandBuffer = m_cmdBuf;
    VkSubmitInfo2 sub{};
    sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
    sub.commandBufferInfoCount = 1;
    sub.pCommandBufferInfos = &cmdS;

    if (vkDevCtx->lock_queue) {
        vkDevCtx->lock_queue(hwDevCtx, m_queueFamilyIdx, 0);
    }
    vkResetFences(m_vkDev, 1, &m_copyFence);
    vkQueueSubmit2(m_queue, 1, &sub, m_copyFence);
    if (vkDevCtx->unlock_queue) {
        vkDevCtx->unlock_queue(hwDevCtx, m_queueFamilyIdx, 0);
    }
    vkWaitForFences(m_vkDev, 1, &m_copyFence, VK_TRUE, UINT64_MAX);

    void *mapped = nullptr;
    if (vkMapMemory(m_vkDev, m_stagingMem, 0, needed, 0, &mapped) != VK_SUCCESS) {
        return false;
    }
    yBuf.resize(yBytes);
    uvBuf.resize(uvBytes);
    std::memcpy(yBuf.data(), mapped, yBytes);
    std::memcpy(uvBuf.data(), static_cast<const uint8_t *>(mapped) + yBytes, uvBytes);
    vkUnmapMemory(m_vkDev, m_stagingMem);
    return true;
}

void SharedVideoDecoder::decodeLoop() {
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    if (!pkt || !frame) {
        av_packet_free(&pkt);
        av_frame_free(&frame);
        return;
    }

    AVStream *stream = m_fmtCtx->streams[m_videoStreamIdx];
    const double timeBaseSec = av_q2d(stream->time_base);
    const int64_t framePtsStep = std::max<int64_t>(
        1, av_rescale_q(1, av_inv_q(av_d2q(m_videoFps, 1000000)), stream->time_base));
    int64_t loopOffsetPts = 0;
    int64_t maxPts = 0;
    int64_t firstPts = 0;
    int64_t lastPts = 0;
    uint64_t loopCount = 0;

    bool decodedFirstFrame = false;
    auto wallAnchor = std::chrono::steady_clock::now();
    double videoAnchor = 0.0;
    double nextPublishVideoSec = 0.0;

    while (!m_stop.load(std::memory_order_acquire)) {
        double effFps = m_videoFps;
        if (decodedFirstFrame) {
            bool wasPaused = false;
            {
                std::unique_lock<std::mutex> lock(m_consumersMutex);
                if (!m_hasActiveConsumer && !m_stop.load(std::memory_order_acquire)) {
                    wasPaused = true;
                    m_cv.wait(lock, [this] {
                        return m_hasActiveConsumer || m_stop.load(std::memory_order_acquire);
                    });
                }
                effFps = m_effectiveFps;
            }
            if (m_stop.load(std::memory_order_acquire)) {
                break;
            }
            if (wasPaused) {
                m_fpsChanged.store(true, std::memory_order_release);
            }
        } else {
            std::lock_guard<std::mutex> lock(m_consumersMutex);
            effFps = m_effectiveFps;
        }

        // Skip non-reference B-frames inside NVDEC when capped at <= 1/4 native FPS
        m_codecCtx->skip_frame =
            (effFps <= m_videoFps * 0.26) ? AVDISCARD_NONREF : AVDISCARD_DEFAULT;

        int ret = av_read_frame(m_fmtCtx, pkt);
        if (ret == AVERROR_EOF) {
            if (av_seek_frame(m_fmtCtx, m_videoStreamIdx, 0, AVSEEK_FLAG_BACKWARD) < 0) {
                qWarning() << "[LowRamVideo] av_seek_frame failed on loop wrap";
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
            ++loopCount;
            loopOffsetPts = maxPts + framePtsStep;
            qInfo() << "[LowRamVideo] Seamless loop wrap #" << loopCount
                    << "nextPtsOffset=" << loopOffsetPts;
            continue;
        } else if (ret < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        if (pkt->stream_index != m_videoStreamIdx) {
            av_packet_unref(pkt);
            continue;
        }

        if (pkt->pts != AV_NOPTS_VALUE) {
            pkt->pts += loopOffsetPts;
            maxPts = std::max(maxPts, pkt->pts);
        }
        if (pkt->dts != AV_NOPTS_VALUE) {
            pkt->dts += loopOffsetPts;
        }

        ret = avcodec_send_packet(m_codecCtx, pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            qWarning() << "[LowRamVideo] avcodec_send_packet error on loop transition, flushing:"
                       << ret;
            avcodec_flush_buffers(m_codecCtx);
            ret = avcodec_send_packet(m_codecCtx, pkt);
        }
        av_packet_unref(pkt);

        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            continue;
        }

        while (!m_stop.load(std::memory_order_acquire)) {
            ret = avcodec_receive_frame(m_codecCtx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            }
            if (ret < 0) {
                qWarning() << "[LowRamVideo] avcodec_receive_frame error:" << ret;
                break;
            }

            if (frame->format != AV_PIX_FMT_VULKAN) {
                av_frame_unref(frame);
                continue;
            }

            bool is10Bit = false;
            if (frame->hw_frames_ctx) {
                auto *hwFrames =
                    reinterpret_cast<AVHWFramesContext *>(frame->hw_frames_ctx->data);
                is10Bit = (hwFrames->sw_format == AV_PIX_FMT_P010 ||
                           hwFrames->sw_format == AV_PIX_FMT_P016);
            }

            if (!m_slotsAllocated && !allocateSlots(frame->width, frame->height, is10Bit)) {
                av_frame_unref(frame);
                m_stop.store(true, std::memory_order_release);
                break;
            }

            {
                std::lock_guard<std::mutex> lock(m_consumersMutex);
                effFps = m_effectiveFps;
            }

            int64_t pts = (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                              ? frame->best_effort_timestamp
                              : frame->pts;
            if (pts == AV_NOPTS_VALUE) {
                pts = decodedFirstFrame ? (lastPts + framePtsStep) : 0;
            }
            lastPts = pts;

            if (!decodedFirstFrame) {
                firstPts = pts;
            }
            const double videoSec = static_cast<double>(pts - firstPts) * timeBaseSec;

            if (!decodedFirstFrame || m_fpsChanged.exchange(false, std::memory_order_acq_rel)) {
                wallAnchor = std::chrono::steady_clock::now();
                videoAnchor = videoSec;
                nextPublishVideoSec = videoSec;
            }

            if (decodedFirstFrame && videoSec + (0.45 / m_videoFps) < nextPublishVideoSec) {
                av_frame_unref(frame);
                continue;
            }

            const auto targetWall =
                wallAnchor + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                 std::chrono::duration<double>(videoSec - videoAnchor));
            {
                std::unique_lock<std::mutex> lock(m_consumersMutex);
                m_cv.wait_until(lock, targetWall, [this] {
                    return m_stop.load(std::memory_order_acquire) ||
                           m_fpsChanged.load(std::memory_order_acquire);
                });
            }

            if (m_stop.load(std::memory_order_acquire)) {
                av_frame_unref(frame);
                break;
            }

            auto now = std::chrono::steady_clock::now();
            if (now - targetWall > std::chrono::duration<double>(3.0 / effFps)) {
                wallAnchor = now;
                videoAnchor = videoSec;
                nextPublishVideoSec = videoSec;
            }

            const int prevIdx = m_latestIdx.load(std::memory_order_acquire);
            const int writeIdx = (prevIdx < 0) ? 0 : ((prevIdx + 1) % kSlotCount);

            if (!copyVkFrameToSlot(frame, writeIdx)) {
                av_frame_unref(frame);
                continue;
            }
            av_frame_unref(frame);

            const uint64_t newSerial = ++m_serialCounter;
            m_latestIdx.store(writeIdx, std::memory_order_release);
            m_latestSerial.store(newSerial, std::memory_order_release);

            nextPublishVideoSec =
                std::max(nextPublishVideoSec + (1.0 / effFps), videoSec + (0.5 / m_videoFps));

            const bool isFirstFrame = !decodedFirstFrame;
            decodedFirstFrame = true;
            notifyConsumers(isFirstFrame, now);
        }
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
}
