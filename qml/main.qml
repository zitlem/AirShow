import QtQuick
import QtQuick.Window
import QtQuick.Controls
import AirShow 1.0

Window {
    id: root
    readonly property bool background: Qt.application.arguments.includes("--background")
    readonly property bool windowed: Qt.application.arguments.includes("--windowed")
    visibility: background ? Window.Hidden : windowed ? Window.Windowed : Window.FullScreen
    width: 1280
    height: 720
    color: "black"
    title: "AirShow"
    // Let Qt accept the close event, including when quitting via SIGTERM.
    onClosing: {
        if (background && connectionBridge.connected)
            connectionBridge.endSessionRequested(connectionBridge.protocol)
    }

    function present() {
        if (windowed) {
            if (!visible || visibility === Window.Minimized) showNormal()
        } else if (visibility !== Window.FullScreen && visibility !== Window.Maximized) {
            showFullScreen()
        }
        if (!active) {
            raise()
            requestActivate()
        }
    }

    function hideIfIdle() {
        if (background && !connectionBridge.connected && !connectionBridge.approvalPending
                && !connectionBridge.pairingPin) hide()
    }

    // --- Cast screen rotation --------------------------------------------
    // Clockwise quarter-turns of the phone screen: 0=0°, 1=90°, 2=180°, 3=270°.
    // Rotate controls step either clockwise or anticlockwise through all four
    // angles. Only available while casting; resets to 0° on disconnect.
    property int rotationSteps: 0
    readonly property int videoRotation: rotationSteps * 90
    readonly property bool videoRotatedSideways: (rotationSteps % 2) === 1

    function rotateVideo(clockwise) {
        root.rotationSteps = (root.rotationSteps + (clockwise ? 1 : 3)) % 4
    }

    Connections {
        target: connectionBridge
        function onConnectedChanged(connected) {
            if (connected) {
                root.present()
            } else {
                root.rotationSteps = 0
                root.hideIfIdle()
            }
        }
        function onApprovalPendingChanged(pending) {
            if (pending) root.present()
            else root.hideIfIdle()
        }
        function onPairingPinChanged() {
            if (connectionBridge.pairingPin) root.present()
            else root.hideIfIdle()
        }
    }

    // Round 40x40 rotate control with an arrow glyph and tooltip.
    component RotateButton: Item {
        id: rotateButton
        property string glyph: ""
        property string tooltip: ""
        signal clicked()

        width: 40
        height: 40

        Rectangle {
            anchors.fill: parent
            radius: 20
            color: rotateMouseArea.containsMouse ? "#E0AAAAFF" : "#B3000000"
        }

        Text {
            anchors.centerIn: parent
            text: rotateButton.glyph
            color: "white"
            font.pixelSize: 24
            font.family: "sans-serif"
        }

        MouseArea {
            id: rotateMouseArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: rotateButton.clicked()
            ToolTip.visible: containsMouse
            ToolTip.delay: 400
            ToolTip.text: rotateButton.tooltip
        }
    }

    // VideoFrameSink receives RGBA frames from GStreamer's appsink and renders
    // them via Qt's scene graph (QSGSimpleTextureNode). Replaces GstGLQt6VideoItem
    // to avoid GStreamer GL context sharing and buffer pool deadlock issues.
    // objectName must match ReceiverWindow.cpp findChild("videoItem") call.
    //
    // For 90°/270°, swap the item's dimensions before rotating around the
    // window center so the rotated video still fills the viewport.
    VideoFrameSink {
        id: videoItem
        objectName: "videoItem"
        forceAspectRatio: true   // D-01: letterbox — preserve aspect ratio, never stretch
        width: root.videoRotatedSideways ? root.height : root.width
        height: root.videoRotatedSideways ? root.width : root.height
        x: (root.width - width) / 2
        y: (root.height - height) / 2
        rotation: root.videoRotation
        transformOrigin: Item.Center
    }

    // DISP-03: Idle/waiting screen — visible when no device is connected.
    // Renders on top of the video item (black video when no stream = seamless).
    IdleScreen {
        anchors.fill: parent
    }

    // DISP-02: Connection status HUD — fades in on connect/disconnect, auto-hides after 3s.
    // Renders on top of the idle screen (appears during transition from idle to active).
    HudOverlay {
        anchors.top: parent.top
        anchors.horizontalCenter: parent.horizontalCenter
    }

    // SEC-01: Approval dialog overlay — appears on top of everything when a new device
    // requests to connect and requireApproval is enabled. Must be the last child so
    // it renders above all other overlays (HudOverlay, mute button, close button).
    ApprovalDialog {
        anchors.fill: parent
    }

    // Track mouse movement to show/hide controls overlay
    MouseArea {
        id: mouseTracker
        anchors.fill: parent
        hoverEnabled: true
        acceptedButtons: Qt.NoButton
        propagateComposedEvents: true

        property bool controlsVisible: false

        onPositionChanged: {
            controlsVisible = true
            hideTimer.restart()
        }

        Timer {
            id: hideTimer
            interval: 3000
            onTriggered: mouseTracker.controlsVisible = false
        }
    }

    // Top-right button row — orientation + fullscreen toggle + close button
    Row {
        anchors {
            top: parent.top
            right: parent.right
            topMargin: 16
            rightMargin: 16
        }
        spacing: 8
        opacity: mouseTracker.controlsVisible || rowHover.hovered ? 0.9 : 0
        visible: opacity > 0

        Behavior on opacity { NumberAnimation { duration: 200 } }

        // Don't fade out from under a resting pointer: the hide timer only
        // restarts on movement, and turning 180° takes two clicks.
        HoverHandler { id: rowHover }

        // Rotation controls — shown only while a device is casting.
        // Anticlockwise / clockwise steps rotate the phone screen in 90° steps.
        RotateButton {
            visible: connectionBridge.connected
            glyph: "\u21BA"   // ↺
            tooltip: "Rotate anticlockwise"
            onClicked: root.rotateVideo(false)
        }

        RotateButton {
            visible: connectionBridge.connected
            glyph: "\u21BB"   // ↻
            tooltip: "Rotate clockwise"
            onClicked: root.rotateVideo(true)
        }

        // Fullscreen toggle button
        Item {
            id: fullscreenButton
            width: 40
            height: 40

            Rectangle {
                anchors.fill: parent
                color: fsMouseArea.containsMouse ? "#E0AAAAFF" : "#B3000000"
                radius: 20
            }

            Text {
                anchors.centerIn: parent
                text: "\u26F6"
                color: "white"
                font.pixelSize: 20
                font.family: "sans-serif"
            }

            MouseArea {
                id: fsMouseArea
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: {
                    root.visibility = root.visibility === Window.FullScreen
                        ? Window.Windowed
                        : Window.FullScreen
                }
            }
        }

        // Close button
        Item {
            id: closeButton
            width: 40
            height: 40

            Rectangle {
                anchors.fill: parent
                color: closeMouseArea.containsMouse ? "#E0FF4444" : "#B3000000"
                radius: 20
            }

            Text {
                anchors.centerIn: parent
                anchors.verticalCenterOffset: 2
                text: "\u2715"
                color: "white"
                font.pixelSize: 20
                font.family: "sans-serif"
            }

            MouseArea {
                id: closeMouseArea
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: root.close()
            }
        }
    }

    // Mute toggle button — D-08 / FOUND-04
    // Styled to match overlay aesthetic (D-15): dark semi-transparent background, white text.
    // Wires to AudioBridge QObject exposed as audioBridge context property.
    Item {
        id: muteButton
        anchors {
            bottom: parent.bottom
            horizontalCenter: parent.horizontalCenter
            bottomMargin: 24
        }
        width: muteLabel.width + 32
        height: muteLabel.height + 16
        opacity: mouseTracker.controlsVisible || muteHover.hovered ? 0.8 : 0
        visible: opacity > 0

        Behavior on opacity { NumberAnimation { duration: 200 } }

        HoverHandler { id: muteHover }

        Rectangle {
            anchors.fill: parent
            color: "#B3000000"
            radius: 6
        }

        Text {
            id: muteLabel
            anchors.centerIn: parent
            text: audioBridge.muted ? "Unmute" : "Mute"
            color: "white"
            font.pixelSize: 16
            font.family: "sans-serif"
        }

        MouseArea {
            anchors.fill: parent
            onClicked: audioBridge.setMuted(!audioBridge.muted)
        }
    }
}
