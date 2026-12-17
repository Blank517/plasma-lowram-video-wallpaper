#pragma once

#include <QMetaObject>
#include <QQuickItem>
#include <QString>

#include <atomic>
#include <memory>

class SharedVideoDecoder;

class LowRamVideoItem : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QString source READ source WRITE setSource NOTIFY sourceChanged)
    Q_PROPERTY(int fillMode READ fillMode WRITE setFillMode NOTIFY fillModeChanged)
    Q_PROPERTY(bool playing READ playing WRITE setPlaying NOTIFY playingChanged)
    Q_PROPERTY(int syncDivisor READ syncDivisor WRITE setSyncDivisor NOTIFY syncDivisorChanged)

public:
    explicit LowRamVideoItem(QQuickItem *parent = nullptr);
    ~LowRamVideoItem() override;

    QString source() const { return m_source; }
    void setSource(const QString &source);

    int fillMode() const { return m_fillMode; }
    void setFillMode(int fillMode);

    bool playing() const { return m_playing; }
    void setPlaying(bool playing);

    int syncDivisor() const { return m_syncDivisor; }
    void setSyncDivisor(int syncDivisor);

signals:
    void sourceChanged();
    void fillModeChanged();
    void playingChanged();
    void syncDivisorChanged();

protected:
    QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;

private slots:
    void scheduleUpdate();
    void onWindowChanged(QQuickWindow *win);
    void onScreenChanged();

private:
    void attachDecoder();
    void detachDecoder();
    void syncActiveState();
    double currentRefreshHz() const;

    QString m_source;
    int m_fillMode = 0; // 0: PreserveAspectCrop, 1: PreserveAspectFit, 2: Stretch
    bool m_playing = true;
    int m_syncDivisor = 1;
    bool m_renderedFirstFrame = false;

    QMetaObject::Connection m_screenConn;
    QMetaObject::Connection m_refreshConn;

    std::shared_ptr<SharedVideoDecoder> m_decoder;
    std::shared_ptr<std::atomic<bool>> m_alive;
    std::atomic<bool> m_updateQueued{false};
};
