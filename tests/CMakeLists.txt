find_package(GTest REQUIRED)
include(GoogleTest)

add_executable(test_pipeline
  test_pipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
)

target_include_directories(test_pipeline PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(test_pipeline PRIVATE
  GTest::gtest_main
  GTest::gmock
  Qt6::Core
  Qt6::Gui
  PkgConfig::GST
)

# Register test filters matching VALIDATION.md per-task verification map
gtest_discover_tests(test_pipeline
  TEST_SUFFIX ""
  PROPERTIES TIMEOUT 30
)

add_executable(test_discovery
  test_discovery.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/LanInterface.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/WifiDirectBeacon.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/platform/WindowsFirewall.cpp
)

target_include_directories(test_discovery PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_compile_definitions(test_discovery PRIVATE
  BUILD_DIR="${CMAKE_BINARY_DIR}"
)

target_link_libraries(test_discovery PRIVATE
  GTest::gtest_main
  GTest::gmock
  Qt6::Core
  Qt6::Network
  PkgConfig::GST   # WindowsFirewall.cpp logs through GLib
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(test_discovery PRIVATE PkgConfig::GIO)
endif()

gtest_discover_tests(test_discovery
  TEST_SUFFIX ""
  PROPERTIES TIMEOUT 30
)

add_executable(test_mdns
  test_mdns.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/DnsMessage.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/MdnsResponder.cpp
)

target_include_directories(test_mdns PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(test_mdns PRIVATE
  GTest::gtest
  Qt6::Core
  Qt6::Network
  PkgConfig::GST   # MdnsResponder logs through GLib
)

gtest_discover_tests(test_mdns
  TEST_SUFFIX ""
  PROPERTIES TIMEOUT 60
)

add_executable(test_display
  test_display.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/SettingsBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
)

target_include_directories(test_display PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(test_display PRIVATE
  GTest::gtest_main
  GTest::gmock
  Qt6::Core
)

gtest_discover_tests(test_display
  TEST_SUFFIX ""
  PROPERTIES TIMEOUT 30
)

add_executable(test_airplay
  test_airplay.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/AirPlayHandler.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/DiscoveryManager.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/WifiDirectBeacon.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/CastCredentials.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastAuth.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/ServiceAdvertiser.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/AvahiAdvertiser.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/BonjourAdvertiser.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/DnsMessage.cpp
  ${CMAKE_SOURCE_DIR}/src/discovery/MdnsResponder.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
)

target_include_directories(test_airplay PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/vendor/uxplay/lib
)

target_link_libraries(test_airplay PRIVATE
  GTest::GTest GTest::Main
  Qt6::Core
  Qt6::Gui
  Qt6::Network
  PkgConfig::GST
  airplay
  PkgConfig::PLIST
  OpenSSL::SSL OpenSSL::Crypto
)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(test_airplay PRIVATE PkgConfig::AVAHI PkgConfig::GIO)
endif()
if(WIN32)
  target_link_libraries(test_airplay PRIVATE iphlpapi ws2_32)
endif()

add_test(NAME test_airplay COMMAND test_airplay)

gtest_discover_tests(test_airplay
  TEST_SUFFIX ""
  PROPERTIES TIMEOUT 30
)

add_executable(test_airplay_pairing test_airplay_pairing.cpp)
target_include_directories(test_airplay_pairing PRIVATE ${UXPLAY_LIB_DIR})
target_link_libraries(test_airplay_pairing PRIVATE
  GTest::gtest
  Qt6::Core Qt6::Network
  airplay PkgConfig::PLIST OpenSSL::SSL OpenSSL::Crypto
)
if(WIN32)
  target_link_libraries(test_airplay_pairing PRIVATE ws2_32)
endif()
gtest_discover_tests(test_airplay_pairing PROPERTIES TIMEOUT 60)

add_executable(test_airplay_mirror test_airplay_mirror.cpp)
target_include_directories(test_airplay_mirror PRIVATE ${UXPLAY_LIB_DIR})
target_link_libraries(test_airplay_mirror PRIVATE
  GTest::gtest
  Qt6::Core Qt6::Network
  airplay PkgConfig::PLIST OpenSSL::SSL OpenSSL::Crypto
)
if(WIN32)
  target_link_libraries(test_airplay_mirror PRIVATE ws2_32)
endif()
gtest_discover_tests(test_airplay_mirror PROPERTIES TIMEOUT 60)

add_executable(test_dlna
  test_dlna.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/DlnaHandler.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
)
target_include_directories(test_dlna PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_dlna PRIVATE
  GTest::gtest_main GTest::gmock
  Qt6::Core Qt6::Gui Qt6::Network PkgConfig::GST ${AIRSHOW_UPNP_TARGET}
)
gtest_discover_tests(test_dlna TEST_SUFFIX "" PROPERTIES TIMEOUT 30)

# Cast CASTV2 unit tests (Phase 06 Plan 01)
# CAST_PROTO_SRCS and CAST_PROTO_HDRS are set as CACHE INTERNAL in the parent CMakeLists.txt
# (populated by protobuf_generate_cpp before add_subdirectory(tests))
add_executable(test_cast
  test_cast.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/CastHandler.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/CastCredentials.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastAuth.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastReceiver.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastSession.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastStreamingOffer.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastStreamingReceiver.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
  ${CAST_PROTO_SRCS}
)

target_include_directories(test_cast PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_BINARY_DIR}
  ${Protobuf_INCLUDE_DIRS}
)

target_link_libraries(test_cast PRIVATE
  GTest::gtest_main
  GTest::gmock
  Qt6::Core
  Qt6::Gui
  Qt6::Network
  PkgConfig::GST
  OpenSSL::SSL
  OpenSSL::Crypto
  protobuf::libprotobuf
)


qt_add_resources(test_cast "cast_auth"
  PREFIX "/cast"
  BASE ${CMAKE_SOURCE_DIR}/resources/cast
  FILES ${CMAKE_SOURCE_DIR}/resources/cast/cast-auth.json
)

gtest_discover_tests(test_cast TEST_SUFFIX "" PROPERTIES TIMEOUT 30)

# Phase 08 Plan 01 — Miracast handler unit tests (MIRA-01, MIRA-03)
add_executable(test_miracast
  test_miracast.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/MiracastHandler.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
)

target_include_directories(test_miracast PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(test_miracast PRIVATE
  GTest::gtest_main
  GTest::gmock
  Qt6::Core
  Qt6::Gui
  Qt6::Network
  PkgConfig::GST
  OpenSSL::SSL
  OpenSSL::Crypto
)


gtest_discover_tests(test_miracast TEST_SUFFIX "" PROPERTIES TIMEOUT 30)

# Phase 09 Plan 01 — AirShow protocol handler unit tests (RECV-01, RECV-03)
add_executable(test_airshow
  test_airshow.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/AirShowHandler.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
)
target_include_directories(test_airshow PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_airshow PRIVATE
  GTest::gtest_main GTest::gmock
  Qt6::Core Qt6::Gui Qt6::Network PkgConfig::GST
  OpenSSL::SSL OpenSSL::Crypto
)
gtest_discover_tests(test_airshow TEST_SUFFIX "" PROPERTIES TIMEOUT 30)

# Phase 07 Plan 01 — SecurityManager unit tests (SEC-01, SEC-02, SEC-03)
add_executable(test_security
  test_security.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/RememberedDevices.cpp
)

target_include_directories(test_security PRIVATE
  ${CMAKE_SOURCE_DIR}/src
)

target_link_libraries(test_security PRIVATE
  GTest::gtest   # test_security.cpp has its own main()
  GTest::gmock
  Qt6::Core
  Qt6::Network
)

gtest_discover_tests(test_security TEST_SUFFIX "" PROPERTIES TIMEOUT 30)

# Security hardening — AirShow framing/approval, Cast Streaming memory bounds,
# shutdown release of blocked approvals.
add_executable(test_security_hardening
  test_security_hardening.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/AirShowHandler.cpp
  ${CMAKE_SOURCE_DIR}/src/protocol/CastCredentials.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastAuth.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastReceiver.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastSession.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastStreamingOffer.cpp
  ${CMAKE_SOURCE_DIR}/src/cast/CastStreamingReceiver.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/pipeline/MediaPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/settings/AppSettings.cpp
  ${CMAKE_SOURCE_DIR}/src/security/SecurityManager.cpp
  ${CAST_PROTO_SRCS}
)
target_include_directories(test_security_hardening PRIVATE
  ${CMAKE_SOURCE_DIR}/src ${CMAKE_BINARY_DIR} ${Protobuf_INCLUDE_DIRS})
target_link_libraries(test_security_hardening PRIVATE
  GTest::gtest_main
  Qt6::Core Qt6::Gui Qt6::Network PkgConfig::GST OpenSSL::SSL OpenSSL::Crypto
  protobuf::libprotobuf)
qt_add_resources(test_security_hardening "cast_auth"
  PREFIX "/cast"
  BASE ${CMAKE_SOURCE_DIR}/resources/cast
  FILES ${CMAKE_SOURCE_DIR}/resources/cast/cast-auth.json
)
gtest_discover_tests(test_security_hardening TEST_SUFFIX "" PROPERTIES TIMEOUT 60)

# Load the actual receiver window without starting the network or media backends.
add_executable(test_window
  test_window.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/ConnectionBridge.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/VideoFrameSink.cpp
)
target_include_directories(test_window PRIVATE ${CMAKE_SOURCE_DIR}/src)
# Same resource paths as in the app. If Qt finds the app's qmldir in the build
# tree (it does on Windows), that file sends it to these paths.
qt_add_resources(test_window "window_qml"
  PREFIX "/qt/qml/AirShow"
  BASE ${CMAKE_SOURCE_DIR}
  FILES
    ${CMAKE_SOURCE_DIR}/qml/main.qml
    ${CMAKE_SOURCE_DIR}/qml/HudOverlay.qml
    ${CMAKE_SOURCE_DIR}/qml/IdleScreen.qml
    ${CMAKE_SOURCE_DIR}/qml/ApprovalDialog.qml
)
target_link_libraries(test_window PRIVATE GTest::gtest Qt6::Quick)
add_test(NAME Window.Manual COMMAND test_window --windowed)
add_test(NAME Window.Background COMMAND test_window --background)
# QT_FORCE_STDERR_LOGGING: on Windows, QML load errors otherwise go to the debugger.
set_tests_properties(Window.Manual Window.Background PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_FORCE_STDERR_LOGGING=1" TIMEOUT 30)
