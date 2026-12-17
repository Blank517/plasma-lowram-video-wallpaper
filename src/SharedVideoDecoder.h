#pragma once

#include <QString>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <vulkan/vulkan.h>

struct AVBufferRef;
struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;

class SharedVideoDecoder : public std::enable_shared_from_this<SharedVideoDecoder> {
public:
    static constexpr int kSlotCount = 3;

    struct VulkanSlot {
        std::mutex mutex;
        VkImage yImg = VK_NULL_HANDLE;
        VkDeviceMemory yMem = VK_NULL_HANDLE;
        VkDeviceSize yMemSize = 0;
        VkImage uvImg = VK_NULL_HANDLE;
        VkDeviceMemory uvMem = VK_NULL_HANDLE;
        VkDeviceSize uvMemSize = 0;
        bool initialized = false;
    };

    static std::shared_ptr<SharedVideoDecoder> acquire(const QString &filePath);

    explicit SharedVideoDecoder(const QString &normalizedPath);
    ~SharedVideoDecoder();

    SharedVideoDecoder(const SharedVideoDecoder &) = delete;
    SharedVideoDecoder &operator=(const SharedVideoDecoder &) = delete;

    void registerConsumer(void *id, std::function<void()> onFrame);
    void unregisterConsumer(void *id);
    void setConsumerState(void *id, bool active, double targetFps);

    uint64_t latestSerial() const {
        return m_latestSerial.load(std::memory_order_acquire);
    }

    int latestSlotIndex() const {
        return m_latestIdx.load(std::memory_order_acquire);
    }

    int width() const { return m_width; }
    int height() const { return m_height; }
    bool is10Bit() const { return m_is10Bit; }
    bool fullRange() const { return m_fullRange; }

    bool exportSlotFds(int slotIdx, int &yFd, uint64_t &yMemSize,
                       int &uvFd, uint64_t &uvMemSize);

    bool copyLatestToCpu(uint64_t &outSerial, int &w, int &h, bool &is10Bit, bool &fullRange,
                         std::vector<uint8_t> &yBuf, std::vector<uint8_t> &uvBuf);

    QString filePath() const { return m_filePath; }

private:
    struct ConsumerEntry {
        std::function<void()> callback;
        bool active = false;
        double targetFps = 60.0;
        std::chrono::steady_clock::time_point nextNotifyTime{};
    };

    bool initDecoder();
    void cleanupDecoder();
    void decodeLoop();
    bool allocateSlots(int width, int height, bool is10Bit);
    void freeSlots();
    bool createExportableImage(int w, int h, VkFormat fmt,
                               VkImage &outImg, VkDeviceMemory &outMem, VkDeviceSize &outSize);
    bool copyVkFrameToSlot(AVFrame *frame, int writeIdx);
    void notifyConsumers(bool forceAll, std::chrono::steady_clock::time_point now);
    void updateActiveSummaryLocked();

    QString m_filePath;

    AVFormatContext *m_fmtCtx = nullptr;
    AVCodecContext *m_codecCtx = nullptr;
    AVBufferRef *m_hwDeviceCtx = nullptr;
    int m_videoStreamIdx = -1;
    double m_videoFps = 60.0;

    int m_width = 0;
    int m_height = 0;
    bool m_is10Bit = false;
    bool m_fullRange = false;

    VkInstance m_vkInst = VK_NULL_HANDLE;
    VkPhysicalDevice m_vkPhysDev = VK_NULL_HANDLE;
    VkDevice m_vkDev = VK_NULL_HANDLE;
    uint32_t m_queueFamilyIdx = 0;
    VkQueue m_queue = VK_NULL_HANDLE;
    VkCommandPool m_cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer m_cmdBuf = VK_NULL_HANDLE;
    VkFence m_copyFence = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR m_vkGetMemoryFdKHR = nullptr;

    // Lazy staging buffer for CPU fallback only
    VkBuffer m_stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory m_stagingMem = VK_NULL_HANDLE;
    VkDeviceSize m_stagingSize = 0;

    VulkanSlot m_slots[kSlotCount];
    std::atomic<int> m_latestIdx{-1};
    std::atomic<uint64_t> m_latestSerial{0};
    uint64_t m_serialCounter = 0;
    bool m_slotsAllocated = false;

    std::mutex m_consumersMutex;
    std::unordered_map<void *, ConsumerEntry> m_consumers;
    std::condition_variable m_cv;
    std::atomic<bool> m_stop{false};
    bool m_hasActiveConsumer = false;
    double m_effectiveFps = 60.0;
    std::atomic<bool> m_fpsChanged{false};

    std::thread m_thread;
};
