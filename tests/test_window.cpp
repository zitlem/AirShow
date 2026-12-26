#include <gtest/gtest.h>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include "ui/ConnectionBridge.h"
#include "ui/VideoFrameSink.h"

class WindowTest : public testing::Test {
protected:
    airshow::ConnectionBridge bridge;
    QQmlApplicationEngine engine;
    QQuickWindow* window = nullptr;
    const bool background = QCoreApplication::arguments().contains("--background");

    void SetUp() override {
        auto* context = engine.rootContext();
        context->setContextProperty("connectionBridge", &bridge);
        context->setContextProperty("appSettings", QVariantMap{
            {"receiverName", "Receiver"}, {"pinEnabled", false}, {"pin", ""}});
        context->setContextProperty("audioBridge", QVariantMap{{"muted", false}});
        engine.load(QUrl("qrc:/qt/qml/AirShow/qml/main.qml"));
        ASSERT_FALSE(engine.rootObjects().isEmpty());
        window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
        ASSERT_NE(window, nullptr);
        QCoreApplication::processEvents();
    }
};

TEST_F(WindowTest, DisconnectRestoresIdleScreenOnlyForManualLaunch) {
    EXPECT_EQ(window->isVisible(), !background);
    bridge.setConnected(true, "Phone", "AirPlay");
    ASSERT_TRUE(window->isVisible());
    window->setProperty("rotationSteps", 1);
    bridge.setConnected(false);
    EXPECT_EQ(window->property("rotationSteps").toInt(), 0);
    EXPECT_EQ(window->visibility(), background ? QWindow::Hidden : QWindow::Windowed);
}

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    QGuiApplication app(argc, argv);
    qmlRegisterType<airshow::VideoFrameSink>("AirShow", 1, 0, "VideoFrameSink");
    return RUN_ALL_TESTS();
}

TEST_F(WindowTest, AbandonedPairingExpiresWithoutSetup) {
    bridge.showPairingPin("0421", 10);
    ASSERT_TRUE(window->isVisible());
    auto* label = window->findChild<QQuickItem*>("pairingPin");
    ASSERT_NE(label, nullptr);
    EXPECT_TRUE(label->isVisible());
    EXPECT_EQ(label->property("text").toString(), "0421");
    QEventLoop loop;
    QObject::connect(&bridge, &airshow::ConnectionBridge::pairingPinChanged, &loop, &QEventLoop::quit);
    QTimer::singleShot(1000, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_TRUE(bridge.pairingPin().isEmpty());
    EXPECT_EQ(window->isVisible(), !background);
}

TEST_F(WindowTest, PairingAndApprovalKeepEachOtherVisible) {
    bridge.showPairingPin("0421");
    bridge.showApprovalRequest("1", "Phone", "AirPlay");
    bridge.clearApprovalRequest("1");
    EXPECT_TRUE(window->isVisible());
    bridge.setConnected(true, "Phone", "AirPlay");
    EXPECT_TRUE(bridge.pairingPin().isEmpty());
    EXPECT_TRUE(window->isVisible());
    bridge.setConnected(false);
    EXPECT_EQ(window->isVisible(), !background);
}

TEST_F(WindowTest, BackgroundCloseRequestsSessionEndBeforeHiding) {
    QString ended;
    QObject::connect(&bridge, &airshow::ConnectionBridge::endSessionRequested,
                     [&](const QString& protocol) {
        EXPECT_TRUE(window->isVisible());
        ended = protocol;
        bridge.setConnected(false);
    });
    bridge.setConnected(true, "Sender", "Cast");
    EXPECT_TRUE(window->close());
    EXPECT_FALSE(window->isVisible());
    EXPECT_EQ(ended, background ? "Cast" : "");
    if (background) {
        bridge.setConnected(true, "New sender", "AirPlay");
        EXPECT_TRUE(window->isVisible());
    }
}

TEST_F(WindowTest, OnlyTheCurrentApprovalCanDismissTheWindow) {
    bridge.showApprovalRequest("old", "A", "DLNA");
    bridge.showApprovalRequest("new", "B", "Cast");
    bridge.clearApprovalRequest("old");
    EXPECT_EQ(bridge.pendingRequestId(), "new");
    EXPECT_TRUE(window->isVisible());
    bridge.clearApprovalRequest("new");
    EXPECT_FALSE(bridge.isApprovalPending());
    EXPECT_TRUE(bridge.pendingDeviceName().isEmpty());
    EXPECT_EQ(window->isVisible(), !background);

    bridge.setConnected(true, "Phone", "AirPlay");
    bridge.showApprovalRequest("third", "C", "DLNA");
    bridge.clearApprovalRequest("third");
    EXPECT_TRUE(window->isVisible());
}
