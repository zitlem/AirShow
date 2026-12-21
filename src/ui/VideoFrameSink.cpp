#include "ui/VideoFrameSink.h"
#include <QSGSimpleTextureNode>
#include <QSGTexture>
#include <QQuickWindow>
#include <QMetaObject>

namespace airshow {

VideoFrameSink::VideoFrameSink(QQuickItem* parent)
    : QQuickItem(parent)
{
    // Required for QQuickItem to participate in scene graph rendering.
    setFlag(QQuickItem::ItemHasContents, true);
}

void VideoFrameSink::setForceAspectRatio(bool v)
{
    if (m_forceAspectRatio == v) return;
    m_forceAspectRatio = v;
    emit forceAspectRatioChanged();
    update();
}

void VideoFrameSink::pushFrame(const QImage& frame)
{
    {
        QMutexLocker lock(&m_mutex);
        m_pendingFrame = frame;
        m_dirty = true;
    }
    // update() must be called on the main/render thread — queue it from the streaming thread.
    QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
}

QSGNode* VideoFrameSink::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*)
{
    QImage frame;
    double frameAr = 0.0;
    {
        QMutexLocker lock(&m_mutex);
        if (m_dirty && !m_pendingFrame.isNull()) {
            frame = m_pendingFrame;
            m_dirty = false;
        }
        if (!m_pendingFrame.isNull()) {
            frameAr = double(m_pendingFrame.width()) / double(m_pendingFrame.height());
        }
    }

    auto* node = static_cast<QSGSimpleTextureNode*>(oldNode);
    if (!node) {
        if (frame.isNull())
            return nullptr;
        node = new QSGSimpleTextureNode();
        node->setFiltering(QSGTexture::Linear);
        node->setOwnsTexture(false);  // We manage texture lifetime explicitly below.
    }

    if (!frame.isNull()) {
        // Delete old texture before replacing (safe — we're on the render thread).
        delete node->texture();

        QSGTexture* tex = window()->createTextureFromImage(frame,
            QQuickWindow::TextureIsOpaque);
        node->setTexture(tex);
    }

    // Apply letterbox/pillarbox if forceAspectRatio is set. Recompute the
    // destination rect even when no new frame arrived, because the item may
    // have been resized or rotated since the last frame.
    QRectF dest = boundingRect();
    if (m_forceAspectRatio && frameAr > 0.0 && dest.width() > 0 && dest.height() > 0) {
        const double itemAr = dest.width() / dest.height();
        if (frameAr > itemAr) {
            // Wider frame than item — pillarbox (black bars on sides).
            const double h = dest.width() / frameAr;
            dest.setTop(dest.top() + (dest.height() - h) / 2.0);
            dest.setHeight(h);
        } else {
            // Taller frame than item — letterbox (black bars top/bottom).
            const double w = dest.height() * frameAr;
            dest.setLeft(dest.left() + (dest.width() - w) / 2.0);
            dest.setWidth(w);
        }
    }
    node->setRect(dest);

    return node;
}

} // namespace airshow
