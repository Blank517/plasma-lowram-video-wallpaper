#include "YuvVideoMaterial.h"

#include <QFileInfo>
#include <QMatrix4x4>

#include <cstring>
#include <dlfcn.h>

namespace {

QString shaderDirectory() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&shaderDirectory), &info) != 0 && info.dli_fname) {
        return QFileInfo(QString::fromUtf8(info.dli_fname)).absolutePath();
    }
    return QStringLiteral(".");
}

struct ColorParams {
    float yOffset;
    float yScale;
    float uvOffset;
    float uvScale;
};

ColorParams computeColorParams(bool is10Bit, bool fullRange) {
    if (fullRange) {
        return {0.0f, 1.0f, 0.5f, 1.0f};
    }
    if (is10Bit) {
        // P010/P016 places 10-bit values in the top 10 bits of uint16 (shifted left by 6)
        return {
            (64.0f * 64.0f) / 65535.0f,
            65535.0f / (876.0f * 64.0f),
            (512.0f * 64.0f) / 65535.0f,
            65535.0f / (896.0f * 64.0f),
        };
    }
    // 8-bit limited range
    return {
        16.0f / 255.0f,
        255.0f / 219.0f,
        128.0f / 255.0f,
        255.0f / 224.0f,
    };
}

} // namespace

YuvVideoMaterial::YuvVideoMaterial() {
    setFlag(Blending, false);
}

QSGMaterialType *YuvVideoMaterial::type() const {
    static QSGMaterialType materialType;
    return &materialType;
}

QSGMaterialShader *YuvVideoMaterial::createShader(QSGRendererInterface::RenderMode) const {
    return new YuvVideoShader();
}

int YuvVideoMaterial::compare(const QSGMaterial *other) const {
    const auto *o = static_cast<const YuvVideoMaterial *>(other);
    if (yTexture != o->yTexture) {
        return yTexture < o->yTexture ? -1 : 1;
    }
    if (uvTexture != o->uvTexture) {
        return uvTexture < o->uvTexture ? -1 : 1;
    }
    if (is10Bit != o->is10Bit) {
        return is10Bit < o->is10Bit ? -1 : 1;
    }
    if (fullRange != o->fullRange) {
        return fullRange < o->fullRange ? -1 : 1;
    }
    return 0;
}

YuvVideoShader::YuvVideoShader() {
    const QString dir = shaderDirectory();
    setShaderFileName(VertexStage, dir + QStringLiteral("/video.vert.qsb"));
    setShaderFileName(FragmentStage, dir + QStringLiteral("/video.frag.qsb"));
}

bool YuvVideoShader::updateUniformData(RenderState &state, QSGMaterial *newMaterial,
                                       QSGMaterial *oldMaterial) {
    bool changed = false;
    QByteArray *buf = state.uniformData();
    if (buf->size() < 84) {
        return false;
    }

    if (state.isMatrixDirty()) {
        const QMatrix4x4 m = state.combinedMatrix();
        std::memcpy(buf->data(), m.constData(), 64);
        changed = true;
    }

    if (state.isOpacityDirty()) {
        const float opacity = state.opacity();
        std::memcpy(buf->data() + 64, &opacity, 4);
        changed = true;
    }

    auto *newMat = static_cast<YuvVideoMaterial *>(newMaterial);
    auto *oldMat = static_cast<YuvVideoMaterial *>(oldMaterial);
    if (!oldMat || newMat->is10Bit != oldMat->is10Bit || newMat->fullRange != oldMat->fullRange) {
        const ColorParams cp = computeColorParams(newMat->is10Bit, newMat->fullRange);
        std::memcpy(buf->data() + 68, &cp.yOffset, 4);
        std::memcpy(buf->data() + 72, &cp.yScale, 4);
        std::memcpy(buf->data() + 76, &cp.uvOffset, 4);
        std::memcpy(buf->data() + 80, &cp.uvScale, 4);
        changed = true;
    }

    return changed;
}

void YuvVideoShader::updateSampledImage(RenderState &state, int binding, QSGTexture **texture,
                                        QSGMaterial *newMaterial, QSGMaterial *) {
    auto *mat = static_cast<YuvVideoMaterial *>(newMaterial);
    if (binding == 1) {
        *texture = mat->yTexture;
    } else if (binding == 2) {
        *texture = mat->uvTexture;
    }
    if (*texture) {
        (*texture)->commitTextureOperations(state.rhi(), state.resourceUpdateBatch());
    }
}
