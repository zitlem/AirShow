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
        engine.load(QUrl::fromLocalFile(MAIN_QML));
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
