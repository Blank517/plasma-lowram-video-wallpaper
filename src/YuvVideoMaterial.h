#pragma once

#include <QSGMaterial>
#include <QSGMaterialShader>
#include <QSGTexture>

class YuvVideoMaterial : public QSGMaterial {
public:
    YuvVideoMaterial();

    QSGMaterialType *type() const override;
    QSGMaterialShader *createShader(QSGRendererInterface::RenderMode renderMode) const override;
    int compare(const QSGMaterial *other) const override;

    QSGTexture *yTexture = nullptr;
    QSGTexture *uvTexture = nullptr;
    bool is10Bit = false;
    bool fullRange = false;
};

class YuvVideoShader : public QSGMaterialShader {
public:
    YuvVideoShader();

    bool updateUniformData(RenderState &state, QSGMaterial *newMaterial,
                           QSGMaterial *oldMaterial) override;
    void updateSampledImage(RenderState &state, int binding, QSGTexture **texture,
                            QSGMaterial *newMaterial, QSGMaterial *oldMaterial) override;
};
