#include "LowRamVideoItem.h"
#include "SharedVideoDecoder.h"
#include "YuvVideoMaterial.h"

#include <QDebug>
#include <QMetaObject>
#include <QOpenGLContext>
#include <QQuickWindow>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGTexture>
#include <QScreen>
#include <rhi/qrhi.h>

#include <GL/gl.h>
#include <GL/glext.h>

#include <algorithm>
#include <cstdint>
#include <unistd.h>
#include <vector>

namespace {

struct GlExtMemProcs {
    PFNGLCREATEMEMORYOBJECTSEXTPROC createMemoryObjects = nullptr;
    PFNGLDELETEMEMORYOBJECTSEXTPROC deleteMemoryObjects = nullptr;
    PFNGLMEMORYOBJECTPARAMETERIVEXTPROC memoryObjectParameteriv = nullptr;
    PFNGLIMPORTMEMORYFDEXTPROC importMemoryFd = nullptr;
    PFNGLTEXSTORAGEMEM2DEXTPROC texStorageMem2D = nullptr;

    bool load(QOpenGLContext *ctx) {
        if (!ctx) {
            return false;
        }
        createMemoryObjects = reinterpret_cast<PFNGLCREATEMEMORYOBJECTSEXTPROC>(
            ctx->getProcAddress("glCreateMemoryObjectsEXT"));
        deleteMemoryObjects = reinterpret_cast<PFNGLDELETEMEMORYOBJECTSEXTPROC>(
            ctx->getProcAddress("glDeleteMemoryObjectsEXT"));
        memoryObjectParameteriv = reinterpret_cast<PFNGLMEMORYOBJECTPARAMETERIVEXTPROC>(
            ctx->getProcAddress("glMemoryObjectParameterivEXT"));
        importMemoryFd = reinterpret_cast<PFNGLIMPORTMEMORYFDEXTPROC>(
            ctx->getProcAddress("glImportMemoryFdEXT"));
        texStorageMem2D = reinterpret_cast<PFNGLTEXSTORAGEMEM2DEXTPROC>(
            ctx->getProcAddress("glTexStorageMem2DEXT"));
        return createMemoryObjects && deleteMemoryObjects && memoryObjectParameteriv &&
               importMemoryFd && texStorageMem2D;
    }
};

class VideoRenderNode : public QSGGeometryNode {
public:
    VideoRenderNode()
        : m_geometry(QSGGeometry::defaultAttributes_TexturedPoint2D(), 4) {
        m_geometry.setDrawingMode(QSGGeometry::DrawTriangleStrip);
        setGeometry(&m_geometry);
        setMaterial(&m_material);
    }

    ~VideoRenderNode() override {
        cleanupResources();
    }

    bool presentLatest(QQuickWindow *win, const std::shared_ptr<SharedVideoDecoder> &decoder) {
        if (!win || !decoder) {
            return false;
        }
        if (m_decoder != decoder) {
            cleanupResources();
            m_decoder = decoder;
        }

        const uint64_t serial = decoder->latestSerial();
        if (serial == 0) {
            return false;
        }
        if (serial == m_presentedSerial && hasValidTextures()) {
            return true;
        }

        const int w = decoder->width();
        const int h = decoder->height();
        const bool is10Bit = decoder->is10Bit();
        const bool fullRange = decoder->fullRange();
        if (w <= 0 || h <= 0) {
            return false;
        }

        if (m_useExtMem) {
            if (!ensureImportedSlots(win, decoder.get(), w, h, is10Bit)) {
                m_useExtMem = false;
            }
        }

        if (m_useExtMem) {
            const int idx = decoder->latestSlotIndex();
            if (idx < 0 || idx >= SharedVideoDecoder::kSlotCount || !m_slots[idx].ySgTex ||
                !m_slots[idx].uvSgTex) {
                return false;
            }

            m_material.yTexture = m_slots[idx].ySgTex;
            m_material.uvTexture = m_slots[idx].uvSgTex;
            m_material.is10Bit = is10Bit;
            m_material.fullRange = fullRange;
            m_presentedSerial = serial;
            markDirty(QSGNode::DirtyMaterial);
            return true;
        }

        // Fallback staging upload (only if GL_EXT_memory_object_fd is unavailable)
        uint64_t cpuSerial = 0;
        int cw = 0, ch = 0;
        bool c10 = false, cFull = false;
        if (!decoder->copyLatestToCpu(cpuSerial, cw, ch, c10, cFull, m_cpuYBuf, m_cpuUVBuf)) {
            return false;
        }
        if (!ensureFallbackTextures(win, cw, ch, c10)) {
            return false;
        }

        QRhi *rhi = win->rhi();
        if (!rhi || rhi->backend() != QRhi::OpenGLES2) {
            return false;
        }
        rhi->makeThreadLocalNativeContextCurrent();
        const GLuint yGl = static_cast<GLuint>(m_fbYRhiTex->nativeTexture().object);
        const GLuint uvGl = static_cast<GLuint>(m_fbUVRhiTex->nativeTexture().object);
        const GLenum dataType = c10 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;

        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glBindTexture(GL_TEXTURE_2D, yGl);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw, ch, GL_RED, dataType, m_cpuYBuf.data());
        glBindTexture(GL_TEXTURE_2D, uvGl);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cw / 2, ch / 2, GL_RG, dataType,
                        m_cpuUVBuf.data());
        glBindTexture(GL_TEXTURE_2D, 0);

        m_material.yTexture = m_fbYSgTex;
        m_material.uvTexture = m_fbUVSgTex;
        m_material.is10Bit = c10;
        m_material.fullRange = cFull;
        m_presentedSerial = cpuSerial;
        markDirty(QSGNode::DirtyMaterial);
        return true;
    }

    void updateGeometry(const QSizeF &itemSize, int fillMode) {
        if (itemSize.width() <= 0.0 || itemSize.height() <= 0.0 || m_texW <= 0 || m_texH <= 0) {
            return;
        }
        if (itemSize == m_lastItemSize && fillMode == m_lastFillMode && m_texW == m_lastGeomW &&
            m_texH == m_lastGeomH) {
            return;
        }

        m_lastItemSize = itemSize;
        m_lastFillMode = fillMode;
        m_lastGeomW = m_texW;
        m_lastGeomH = m_texH;

        const float iw = static_cast<float>(itemSize.width());
        const float ih = static_cast<float>(itemSize.height());
        const float itemAspect = iw / ih;
        const float videoAspect = static_cast<float>(m_texW) / static_cast<float>(m_texH);

        float x0 = 0.0f, y0 = 0.0f, x1 = iw, y1 = ih;
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;

        if (fillMode == 0) {
            // PreserveAspectCrop
            if (videoAspect > itemAspect) {
                const float scale = itemAspect / videoAspect;
                u0 = 0.5f - 0.5f * scale;
                u1 = 0.5f + 0.5f * scale;
            } else if (videoAspect < itemAspect) {
                const float scale = videoAspect / itemAspect;
                v0 = 0.5f - 0.5f * scale;
                v1 = 0.5f + 0.5f * scale;
            }
        } else if (fillMode == 1) {
            // PreserveAspectFit
            if (videoAspect > itemAspect) {
                const float fitH = iw / videoAspect;
                y0 = 0.5f * (ih - fitH);
                y1 = y0 + fitH;
            } else if (videoAspect < itemAspect) {
                const float fitW = ih * videoAspect;
                x0 = 0.5f * (iw - fitW);
                x1 = x0 + fitW;
            }
        }

        auto *v = m_geometry.vertexDataAsTexturedPoint2D();
        v[0].set(x0, y0, u0, v0);
        v[1].set(x0, y1, u0, v1);
        v[2].set(x1, y0, u1, v0);
        v[3].set(x1, y1, u1, v1);
        markDirty(QSGNode::DirtyGeometry);
    }

    int texWidth() const { return m_texW; }
    int texHeight() const { return m_texH; }

private:
    struct ImportedSlot {
        GLuint yMemObj = 0;
        GLuint uvMemObj = 0;
        GLuint yGlTex = 0;
        GLuint uvGlTex = 0;
        QSGTexture *ySgTex = nullptr;
        QSGTexture *uvSgTex = nullptr;
    };

    bool hasValidTextures() const {
        if (m_useExtMem) {
            return m_slotsImported && m_slots[0].ySgTex && m_slots[0].uvSgTex;
        }
        return m_fbYSgTex && m_fbUVSgTex;
    }

    bool ensureImportedSlots(QQuickWindow *win, SharedVideoDecoder *decoder,
                             int w, int h, bool is10Bit) {
        if (m_slotsImported && m_texW == w && m_texH == h && m_tex10Bit == is10Bit) {
            return true;
        }

        cleanupResources();
        m_decoder = decoder->shared_from_this();

        QRhi *rhi = win->rhi();
        if (!rhi || rhi->backend() != QRhi::OpenGLES2) {
            qWarning() << "[LowRamVideo] Non-OpenGL RHI backend; using staging fallback";
            return false;
        }
        rhi->makeThreadLocalNativeContextCurrent();
        QOpenGLContext *glCtx = QOpenGLContext::currentContext();
        if (!m_glExt.load(glCtx)) {
            qWarning() << "[LowRamVideo] GL_EXT_memory_object_fd unavailable; using staging fallback";
            return false;
        }

        const bool use16 = is10Bit && rhi->isTextureFormatSupported(QRhiTexture::R16) &&
                           rhi->isTextureFormatSupported(QRhiTexture::RG16);
        if (is10Bit && !use16) {
            qWarning() << "[LowRamVideo] R16/RG16 unsupported by QRhi; using staging fallback";
            return false;
        }

        const QRhiTexture::Format yRhiFmt = use16 ? QRhiTexture::R16 : QRhiTexture::R8;
        const QRhiTexture::Format uvRhiFmt = use16 ? QRhiTexture::RG16 : QRhiTexture::RG8;
        const GLenum yIntFmt = use16 ? GL_R16 : GL_R8;
        const GLenum uvIntFmt = use16 ? GL_RG16 : GL_RG8;

        m_rhi = rhi;

        auto importPlane = [&](int fd, uint64_t memSize, GLenum internalFmt,
                               QRhiTexture::Format rhiFmt, int tw, int th,
                               GLuint &outMem, GLuint &outTex, QSGTexture *&outSgTex) -> bool {
            while (glGetError() != GL_NO_ERROR) {}

            m_glExt.createMemoryObjects(1, &outMem);
            const GLint dedicated = GL_TRUE;
            m_glExt.memoryObjectParameteriv(outMem, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
            m_glExt.importMemoryFd(outMem, memSize, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
            GLenum err = glGetError();
            if (err != GL_NO_ERROR) {
                qWarning() << "[LowRamVideo] glImportMemoryFdEXT failed, GL error:" << err;
                ::close(fd);
                return false;
            }

            glGenTextures(1, &outTex);
            glBindTexture(GL_TEXTURE_2D, outTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            m_glExt.texStorageMem2D(GL_TEXTURE_2D, 1, internalFmt, tw, th, outMem, 0);
            err = glGetError();
            glBindTexture(GL_TEXTURE_2D, 0);
            if (err != GL_NO_ERROR) {
                qWarning() << "[LowRamVideo] glTexStorageMem2DEXT failed, GL error:" << err;
                return false;
            }

            QRhiTexture *rhiTex = rhi->newTexture(rhiFmt, QSize(tw, th));
            if (!rhiTex || !rhiTex->createFrom({static_cast<quint64>(outTex), 0})) {
                delete rhiTex;
                return false;
            }
            outSgTex = win->createTextureFromRhiTexture(rhiTex, QQuickWindow::TextureIsOpaque);
            if (!outSgTex) {
                delete rhiTex;
                return false;
            }
            outSgTex->setFiltering(QSGTexture::Linear);
            outSgTex->setHorizontalWrapMode(QSGTexture::ClampToEdge);
            outSgTex->setVerticalWrapMode(QSGTexture::ClampToEdge);
            return true;
        };

        for (int i = 0; i < SharedVideoDecoder::kSlotCount; ++i) {
            int yFd = -1, uvFd = -1;
            uint64_t yMemSize = 0, uvMemSize = 0;
            if (!decoder->exportSlotFds(i, yFd, yMemSize, uvFd, uvMemSize)) {
                qWarning() << "[LowRamVideo] exportSlotFds failed on slot" << i;
                cleanupResources();
                return false;
            }

            if (!importPlane(yFd, yMemSize, yIntFmt, yRhiFmt, w, h,
                             m_slots[i].yMemObj, m_slots[i].yGlTex, m_slots[i].ySgTex)) {
                ::close(uvFd);
                cleanupResources();
                return false;
            }
            if (!importPlane(uvFd, uvMemSize, uvIntFmt, uvRhiFmt, w / 2, h / 2,
                             m_slots[i].uvMemObj, m_slots[i].uvGlTex, m_slots[i].uvSgTex)) {
                cleanupResources();
                return false;
            }
        }

        m_texW = w;
        m_texH = h;
        m_tex10Bit = is10Bit;
        m_slotsImported = true;
        qInfo() << "[LowRamVideo] Vulkan->GL zero-copy memory objects imported for"
                << w << "x" << h << "(3 slots, 16bit=" << use16 << ")";
        return true;
    }

    bool ensureFallbackTextures(QQuickWindow *win, int w, int h, bool is10Bit) {
        if (m_fbYSgTex && m_fbUVSgTex && m_texW == w && m_texH == h && m_tex10Bit == is10Bit) {
            return true;
        }
        cleanupResources();

        QRhi *rhi = win->rhi();
        if (!rhi) {
            return false;
        }
        const bool use16 = is10Bit && rhi->isTextureFormatSupported(QRhiTexture::R16) &&
                           rhi->isTextureFormatSupported(QRhiTexture::RG16);
        m_fbYRhiTex = rhi->newTexture(use16 ? QRhiTexture::R16 : QRhiTexture::R8, QSize(w, h));
        m_fbUVRhiTex =
            rhi->newTexture(use16 ? QRhiTexture::RG16 : QRhiTexture::RG8, QSize(w / 2, h / 2));
        if (!m_fbYRhiTex || !m_fbUVRhiTex || !m_fbYRhiTex->create() || !m_fbUVRhiTex->create()) {
            delete m_fbYRhiTex;
            delete m_fbUVRhiTex;
            m_fbYRhiTex = nullptr;
            m_fbUVRhiTex = nullptr;
            return false;
        }
        m_fbYSgTex = win->createTextureFromRhiTexture(m_fbYRhiTex, QQuickWindow::TextureIsOpaque);
        m_fbUVSgTex = win->createTextureFromRhiTexture(m_fbUVRhiTex, QQuickWindow::TextureIsOpaque);
        if (!m_fbYSgTex || !m_fbUVSgTex) {
            delete m_fbYSgTex;
            delete m_fbUVSgTex;
            m_fbYSgTex = nullptr;
            m_fbUVSgTex = nullptr;
            return false;
        }
        for (QSGTexture *tex : {m_fbYSgTex, m_fbUVSgTex}) {
            tex->setFiltering(QSGTexture::Linear);
            tex->setHorizontalWrapMode(QSGTexture::ClampToEdge);
            tex->setVerticalWrapMode(QSGTexture::ClampToEdge);
        }
        m_rhi = rhi;
        m_texW = w;
        m_texH = h;
        m_tex10Bit = is10Bit;
        return true;
    }

    void cleanupResources() {
        m_material.yTexture = nullptr;
        m_material.uvTexture = nullptr;

        if (m_rhi) {
            m_rhi->makeThreadLocalNativeContextCurrent();
        }

        for (auto &slot : m_slots) {
            delete slot.ySgTex;
            slot.ySgTex = nullptr;
            delete slot.uvSgTex;
            slot.uvSgTex = nullptr;

            if (slot.yGlTex) {
                glDeleteTextures(1, &slot.yGlTex);
                slot.yGlTex = 0;
            }
            if (slot.uvGlTex) {
                glDeleteTextures(1, &slot.uvGlTex);
                slot.uvGlTex = 0;
            }
            if (m_glExt.deleteMemoryObjects) {
                if (slot.yMemObj) {
                    m_glExt.deleteMemoryObjects(1, &slot.yMemObj);
                    slot.yMemObj = 0;
                }
                if (slot.uvMemObj) {
                    m_glExt.deleteMemoryObjects(1, &slot.uvMemObj);
                    slot.uvMemObj = 0;
                }
            }
        }

        delete m_fbYSgTex;
        m_fbYSgTex = nullptr;
        delete m_fbUVSgTex;
        m_fbUVSgTex = nullptr;
        m_fbYRhiTex = nullptr;
        m_fbUVRhiTex = nullptr;

        m_rhi = nullptr;
        m_slotsImported = false;
        m_texW = 0;
        m_texH = 0;
        m_presentedSerial = 0;
        m_lastItemSize = {};
        m_lastFillMode = -1;
        m_lastGeomW = 0;
        m_lastGeomH = 0;
        m_decoder.reset();
    }

    QSGGeometry m_geometry;
    YuvVideoMaterial m_material;

    std::shared_ptr<SharedVideoDecoder> m_decoder;
    QRhi *m_rhi = nullptr;
    GlExtMemProcs m_glExt;

    ImportedSlot m_slots[SharedVideoDecoder::kSlotCount];
    bool m_slotsImported = false;
    bool m_useExtMem = true;

    QRhiTexture *m_fbYRhiTex = nullptr;
    QRhiTexture *m_fbUVRhiTex = nullptr;
    QSGTexture *m_fbYSgTex = nullptr;
    QSGTexture *m_fbUVSgTex = nullptr;

    int m_texW = 0;
    int m_texH = 0;
    bool m_tex10Bit = false;
    uint64_t m_presentedSerial = 0;

    QSizeF m_lastItemSize;
    int m_lastFillMode = -1;
    int m_lastGeomW = 0;
    int m_lastGeomH = 0;

    std::vector<uint8_t> m_cpuYBuf;
    std::vector<uint8_t> m_cpuUVBuf;
};

} // namespace

LowRamVideoItem::LowRamVideoItem(QQuickItem *parent)
    : QQuickItem(parent)
    , m_alive(std::make_shared<std::atomic<bool>>(true)) {
    setFlag(ItemHasContents, true);
    connect(this, &QQuickItem::windowChanged, this, &LowRamVideoItem::onWindowChanged);
}

LowRamVideoItem::~LowRamVideoItem() {
    m_alive->store(false, std::memory_order_release);
    disconnect(m_screenConn);
    disconnect(m_refreshConn);
    detachDecoder();
}

void LowRamVideoItem::setSource(const QString &source) {
    if (m_source == source) {
        return;
    }
    m_source = source;
    attachDecoder();
    emit sourceChanged();
    update();
}

void LowRamVideoItem::setFillMode(int fillMode) {
    if (m_fillMode == fillMode) {
        return;
    }
    m_fillMode = fillMode;
    emit fillModeChanged();
    update();
}

void LowRamVideoItem::setPlaying(bool playing) {
    if (m_playing == playing) {
        return;
    }
    m_playing = playing;
    syncActiveState();
    if (m_playing) {
        update();
    }
    emit playingChanged();
}

void LowRamVideoItem::setSyncDivisor(int syncDivisor) {
    const int clamped = std::max(1, syncDivisor);
    if (m_syncDivisor == clamped) {
        return;
    }
    m_syncDivisor = clamped;
    syncActiveState();
    emit syncDivisorChanged();
}

void LowRamVideoItem::itemChange(ItemChange change, const ItemChangeData &value) {
    QQuickItem::itemChange(change, value);
    if (change == ItemVisibleHasChanged) {
        syncActiveState();
    }
}

void LowRamVideoItem::onWindowChanged(QQuickWindow *win) {
    disconnect(m_screenConn);
    disconnect(m_refreshConn);
    if (win) {
        m_screenConn = connect(win, &QWindow::screenChanged, this, &LowRamVideoItem::onScreenChanged);
        if (QScreen *scr = win->screen()) {
            m_refreshConn =
                connect(scr, &QScreen::refreshRateChanged, this, &LowRamVideoItem::syncActiveState);
        }
    }
    syncActiveState();
}

void LowRamVideoItem::onScreenChanged() {
    disconnect(m_refreshConn);
    if (QQuickWindow *win = window()) {
        if (QScreen *scr = win->screen()) {
            m_refreshConn =
                connect(scr, &QScreen::refreshRateChanged, this, &LowRamVideoItem::syncActiveState);
        }
    }
    syncActiveState();
}

double LowRamVideoItem::currentRefreshHz() const {
    if (QQuickWindow *win = window()) {
        if (QScreen *scr = win->screen()) {
            const qreal hz = scr->refreshRate();
            if (hz > 1.0) {
                return static_cast<double>(hz);
            }
        }
    }
    return 180.0;
}

void LowRamVideoItem::attachDecoder() {
    detachDecoder();
    m_renderedFirstFrame = false;
    if (m_source.isEmpty()) {
        return;
    }

    m_decoder = SharedVideoDecoder::acquire(m_source);
    if (!m_decoder) {
        return;
    }

    std::weak_ptr<std::atomic<bool>> weakAlive = m_alive;
    LowRamVideoItem *self = this;
    m_decoder->registerConsumer(this, [self, weakAlive]() {
        auto alive = weakAlive.lock();
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        bool expected = false;
        if (self->m_updateQueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(self, "scheduleUpdate", Qt::QueuedConnection);
        }
    });
    syncActiveState();
    if (m_decoder->latestSerial() > 0) {
        update();
    }
}

void LowRamVideoItem::detachDecoder() {
    if (m_decoder) {
        m_decoder->unregisterConsumer(this);
        m_decoder.reset();
    }
}

void LowRamVideoItem::syncActiveState() {
    if (m_decoder) {
        const double targetFps = currentRefreshHz() / static_cast<double>(std::max(1, m_syncDivisor));
        m_decoder->setConsumerState(this, m_playing && isVisible(), targetFps);
    }
}

void LowRamVideoItem::scheduleUpdate() {
    m_updateQueued.store(false, std::memory_order_release);
    if (m_alive->load(std::memory_order_acquire) && (m_playing || !m_renderedFirstFrame)) {
        update();
    }
}

QSGNode *LowRamVideoItem::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) {
    if (!m_decoder || width() <= 0 || height() <= 0 || m_decoder->latestSerial() == 0) {
        delete oldNode;
        return nullptr;
    }

    auto *node = static_cast<VideoRenderNode *>(oldNode);
    if (!m_playing && m_renderedFirstFrame && node && node->texWidth() > 0) {
        node->updateGeometry(size(), m_fillMode);
        return node;
    }

    if (!node) {
        node = new VideoRenderNode();
    }

    if (!node->presentLatest(window(), m_decoder) || node->texWidth() <= 0) {
        delete node;
        return nullptr;
    }

    m_renderedFirstFrame = true;
    node->updateGeometry(size(), m_fillMode);
    return node;
}
