#include "ui/ReceiverWindow.h"
#include "pipeline/MediaPipeline.h"
#include "ui/AudioBridge.h"
#include "ui/ConnectionBridge.h"
#include "ui/SettingsBridge.h"
#include "ui/VideoFrameSink.h"
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QUrl>
#include <QQuickWindow>
#include <QDebug>

namespace airshow {

ReceiverWindow::ReceiverWindow(MediaPipeline& pipeline, AppSettings& settings)
    : m_pipeline(pipeline), m_settings(settings) {}

ReceiverWindow::~ReceiverWindow() {
    m_pipeline.setVideoFrameCallback(nullptr);
    m_pipeline.setQmlVideoItem(nullptr);
    // Setting the pipelines to NULL waits for their streaming threads to finish
    m_pipeline.stop();
}

bool ReceiverWindow::load() {
    // VideoFrameSink is a C++ QML_ELEMENT registered in the AirShow module.
    // No GStreamer preloading needed (we use appsink, not qml6glsink).

    // Expose AudioBridge to QML as "audioBridge" context property.
    // AudioBridge is parented to the QML engine so it is destroyed with it.
    auto* audioBridge = new AudioBridge(m_pipeline, &m_engine);
    m_engine.rootContext()->setContextProperty("audioBridge", audioBridge);

    // Per D-05: ConnectionBridge exposes connected/deviceName/protocol to QML.
    // Phase 4 protocol handlers will call connBridge->setConnected() to drive UI state.
    auto* connBridge = new ConnectionBridge(&m_engine);
    m_connectionBridge = connBridge;  // Store for connectionBridge() accessor
    m_engine.rootContext()->setContextProperty("connectionBridge", connBridge);

    // Per D-10: SettingsBridge exposes receiverName to QML for the idle screen.
    // Phase 7 will wire live updates; Phase 3 reads the name once at startup.
    auto* settingsBridge = new SettingsBridge(m_settings, &m_engine);
    m_engine.rootContext()->setContextProperty("appSettings", settingsBridge);

    m_engine.load(QUrl(QStringLiteral("qrc:/qt/qml/AirShow/qml/main.qml")));

    if (m_engine.rootObjects().isEmpty()) {
        qWarning("ReceiverWindow::load — QML engine failed to load main.qml");
        return false;
    }

    auto* window = qobject_cast<QQuickWindow*>(m_engine.rootObjects().first());
    if (!window) {
        qWarning("ReceiverWindow::load — root object is not a QQuickWindow");
        return false;
    }

    // A hidden window has no scene graph yet. The appsink delivers CPU
    // images, so wire it on the GUI thread before any receiver can connect.
    auto* videoItem = window->findChild<VideoFrameSink*>("videoItem");
    if (!videoItem) {
        qWarning("ReceiverWindow — could not find VideoFrameSink named 'videoItem'");
        return false;
    }
    m_pipeline.setQmlVideoItem(videoItem);
    m_pipeline.setVideoFrameCallback([videoItem](QImage frame) {
        videoItem->pushFrame(frame);
    });
    if (!m_pipeline.initAppsrcPipeline(videoItem)) {
        qWarning("ReceiverWindow — MediaPipeline::initAppsrcPipeline() failed");
        return false;
    }
    return true;
}

} // namespace airshow
