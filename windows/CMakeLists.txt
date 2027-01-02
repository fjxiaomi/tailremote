cmake_minimum_required(VERSION 3.24)
set(TAILREMOTE_VERSION "2.0.0" CACHE STRING "Release version (e.g. 1.0.2 or v1.0.2)")
string(REGEX REPLACE "^[vV]" "" _tv_ver "${TAILREMOTE_VERSION}")
if(_tv_ver MATCHES "^([0-9]+\\.[0-9]+\\.[0-9]+)")
  set(TV_NUMERIC_VERSION "${CMAKE_MATCH_1}")
else()
  set(TV_NUMERIC_VERSION "2.0.0")
endif()
project(TailRemoteWindows VERSION ${TV_NUMERIC_VERSION} LANGUAGES C CXX RC)
function(tv_add_version_rc target desc internal orig)
  set(TV_FILE_DESCRIPTION "${desc}")
  set(TV_INTERNAL_NAME "${internal}")
  set(TV_ORIGINAL_FILENAME "${orig}")
  set(rc_file "${CMAKE_CURRENT_BINARY_DIR}/${target}_version.rc")
  configure_file("${CMAKE_CURRENT_SOURCE_DIR}/Version.rc.in" "${rc_file}" @ONLY)
  target_sources(${target} PRIVATE "${rc_file}")
endfunction()
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
  foreach(_flag_var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_MINSIZEREL)
    string(REGEX REPLACE "(^| )[/-]EH[ascr-]+" "" ${_flag_var} "${${_flag_var}}")
  endforeach()
  foreach(_flag_var CMAKE_C_FLAGS_RELEASE CMAKE_CXX_FLAGS_RELEASE)
    string(REGEX REPLACE "(^| )[/-]Ob[0-9]" "" ${_flag_var} "${${_flag_var}}")
  endforeach()
  set(_tv_is_mixed_target "$<OR:$<STREQUAL:$<TARGET_PROPERTY:NAME>,media>,$<STREQUAL:$<TARGET_PROPERTY:NAME>,rtc>,$<STREQUAL:$<TARGET_PROPERTY:NAME>,tailrtc>>")
  set(_tv_is_setup_target "$<STREQUAL:$<TARGET_PROPERTY:NAME>,TailRemote.Setup>")
  add_compile_options(
    $<$<CONFIG:Release>:/O1>
    $<$<AND:$<CONFIG:Release>,$<NOT:${_tv_is_mixed_target}>>:/Ob0>
    $<$<CONFIG:Release>:/Gy>
    $<$<CONFIG:Release>:/Gw>
    $<$<AND:$<CONFIG:Release>,$<NOT:${_tv_is_setup_target}>>:/GL>
    $<$<CONFIG:Release>:/Zc:inline>
    $<$<COMPILE_LANGUAGE:CXX>:/GR->
    $<$<COMPILE_LANGUAGE:CXX>:/EHs-c->
  )
  add_compile_definitions(
    $<$<COMPILE_LANGUAGE:CXX>:_USE_STD_VECTOR_ALGORITHMS=0>
    $<$<COMPILE_LANGUAGE:CXX>:_HAS_STATIC_RTTI=0>
    $<$<COMPILE_LANGUAGE:CXX>:_HAS_EXCEPTIONS=0>
  )
  add_link_options(
    $<$<CONFIG:Release>:/OPT:REF>
    $<$<CONFIG:Release>:/OPT:ICF=10>
    $<$<AND:$<CONFIG:Release>,$<NOT:${_tv_is_setup_target}>>:/LTCG>
    $<$<CONFIG:Release>:/INCREMENTAL:NO>
    $<$<CONFIG:Release>:/DEBUG:NONE>
    $<$<CONFIG:Release>:/EMITTOOLVERSIONINFO:NO>
    $<$<CONFIG:Release>:/Brepro>
    $<$<CONFIG:Release>:/NOCOFFGRPINFO>
  )
  set(CMAKE_STATIC_LINKER_FLAGS_RELEASE "${CMAKE_STATIC_LINKER_FLAGS_RELEASE} /LTCG")
endif()

add_library(noeh_stubs OBJECT host/NoEhStubs.cpp)
add_library(media STATIC
  host/media/SehGuard.c
  host/focus/TextFocusProbe.cpp
  host/media/WgcTrayBridge.cpp
  host/media/WindowTarget.cpp
  host/media/WindowMenu.cpp
  host/media/HostedGame.cpp
  host/media/HostedCapture.cpp
  host/media/WindowPaintCapture.cpp
  host/media/Desktop.cpp
  host/media/DesktopCapture.cpp
  host/media/DesktopColor.cpp
  host/media/DesktopGdi.cpp
  host/media/Encoder.cpp
  host/media/EncoderFrame.cpp
  host/media/EncoderSelection.cpp
)
target_sources(media INTERFACE $<TARGET_OBJECTS:noeh_stubs>)
target_include_directories(media PUBLIC host host/json)
target_compile_options(media PUBLIC /utf-8)
target_compile_definitions(media PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
if(MSVC)
  target_link_options(media PUBLIC $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
endif()
target_link_libraries(media PUBLIC dwmapi wtsapi32 $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> advapi32 uuid uiautomationcore d3d11 d3dcompiler dxgi shcore windowsapp mfplat mfuuid ole32 oleaut32 winmm)

set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

add_subdirectory("../tailvision" "${CMAKE_CURRENT_BINARY_DIR}/tailvision")

add_library(rtc STATIC
  host/json/Json.cpp
  host/input/Stylus.cpp
  host/rtc/WindowInput.cpp
  host/rtc/WindowRestore.cpp
  host/rtc/Input.cpp
  host/rtc/RtcMedia.cpp
  host/rtc/Session.cpp
  host/rtc/Loopback.cpp
  ../shared/TailOpus.c
)
target_include_directories(rtc PRIVATE ../shared)
set_target_properties(rtc PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_definitions(rtc PUBLIC _WIN32_WINNT=0x0A00)
target_compile_options(rtc PUBLIC /utf-8)
target_link_libraries(rtc PUBLIC media tailrtc tailvision ws2_32 iphlpapi avrt
  ole32 oleaut32 crypt32 bcrypt advapi32 shell32 user32 gdi32 shlwapi uuid mf mfplat mfuuid d3dcompiler dwmapi winmm wtsapi32)

if(MSVC)
  # Keep /Ob1 on hot per-frame / per-packet TUs; compile cold control-plane TUs with /Ob0 for size.
  set(_tv_hot_tus
    DesktopCapture.cpp DesktopColor.cpp Encoder.cpp EncoderFrame.cpp TailOpus.c
    tailrtc_crypto.c tailrtc_send.c
    srtp_wrap.c rtp_rtcp.c bwe.c tailrtc_media.c tailrtc_transport.c sctp_data.c
  )
  foreach(_tgt media rtc tailrtc)
    get_target_property(_src_dir ${_tgt} SOURCE_DIR)
    get_target_property(_srcs ${_tgt} SOURCES)
    foreach(_src IN LISTS _srcs)
      if(_src MATCHES "^\\$<")
        continue()
      endif()
      if(IS_ABSOLUTE "${_src}")
        set(_src_path "${_src}")
      else()
        set(_src_path "${_src_dir}/${_src}")
      endif()
      get_filename_component(_name "${_src_path}" NAME)
      if(_name STREQUAL "WindowPaintCapture.cpp")
        # 离屏路径逐像素转换整幅图像，禁用内联会让每个像素执行多次函数调用。
        set_source_files_properties("${_src_path}" TARGET_DIRECTORY ${_tgt} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/O2;/Ob2>")
      elseif(_name IN_LIST _tv_hot_tus)
        set_source_files_properties("${_src_path}" TARGET_DIRECTORY ${_tgt} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/Ob1>")
      else()
        set_source_files_properties("${_src_path}" TARGET_DIRECTORY ${_tgt} PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Release>:/Ob0>")
      endif()
    endforeach()
  endforeach()
endif()

add_library(host STATIC
  host/DisplayModes.cpp
  host/transfer/DropTargetProbe.cpp
  host/Host.cpp
  host/HostAuth.cpp
  host/direct/DirectTls.cpp
  host/direct/DirectAuth.cpp
  host/HostRoutes.cpp
  host/HostSessionRoutes.cpp
  host/TailHTTP.cpp
  host/Tailnet.cpp
  host/SettingsStore.cpp
  host/HttpClient.cpp
  host/Preferences.cpp
  host/Peer.cpp
  host/Service.cpp
  host/cli/Cli.cpp
  host/cli/CliStatus.cpp
  host/cli/CliService.cpp
  host/transfer/Transfer.cpp
  host/transfer/TransferClipboard.cpp
  host/transfer/TransferClipboardBridge.cpp
  host/DirectNetwork.cpp
  host/mdns/DirectMdns.cpp
  host/Firewall.cpp
  host/WakeOnLAN.cpp
  host/I18n.cpp
  host/updater/Updater.cpp
  host/updater/UpdaterApply.cpp
  host/VirtualDisplay.cpp
  host/VirtualDisplayPackage.cpp
)
target_include_directories(host PRIVATE ${MBEDTLS_INCLUDE_DIR})
target_compile_definitions(host PRIVATE TAILRTC_DTLS_SERVER_ONLY=1)
target_link_libraries(host PUBLIC rtc winhttp wtsapi32 userenv wintrust version setupapi cfgmgr32 newdev windowscodecs powrprof)

add_executable(TailRemote WIN32
  host/Main.cpp
  host/direct/PairTray.cpp
  Packaging/Icon.rc
  panel/Panel.cpp
  panel/PanelMessages.cpp
  panel/PanelLayout.cpp
  panel/PanelDraw.cpp
  panel/PanelPeer.cpp
  panel/PanelActions.cpp
  panel/PanelRender.cpp
  panel/PanelDialogs.cpp
  panel/PanelPopupMenu.cpp
  panel/PanelUia.cpp
  ../shared/MiniQr.c
  panel/app.manifest
  installer/Installer.cpp
  installer/InstallerCore.cpp
  installer/InstallerPayload.cpp
  installer/InstallerWorker.cpp
  installer/LzmaBcj.c
  installer/TarUnpack.c
)
tv_add_version_rc(TailRemote "TailRemote" "TailRemote" "TailRemote.exe")
target_include_directories(TailRemote PRIVATE host panel installer ../shared)
target_link_libraries(TailRemote PRIVATE host comctl32 d2d1 dwrite uiautomationcore)

# Windows 会话监护是单独的最小权限二进制，不链接 RTC、HTTP、输入、桌面主机或登录接口。
add_executable(TailRemote.Apps.Guard WIN32 apps/guard/GuardService.cpp apps/guard/GuardSetup.cpp apps/guard/GuardPipe.cpp)
target_include_directories(TailRemote.Apps.Guard PRIVATE host)
target_compile_definitions(TailRemote.Apps.Guard PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(TailRemote.Apps.Guard PRIVATE /utf-8 /W4)
target_link_libraries(TailRemote.Apps.Guard PRIVATE advapi32 ole32 shell32 bcrypt)
tv_add_version_rc(TailRemote.Apps.Guard "TailRemote Apps Session Guard" "TailRemote.Apps.Guard" "TailRemote.Apps.Guard.exe")
set(guard_rc "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/AppsGuard.rc")
file(GENERATE OUTPUT "${guard_rc}" CONTENT "303 RCDATA \"$<TARGET_FILE:TailRemote.Apps.Guard>\"
" NEWLINE_STYLE CRLF)

# 将专用页面及现有二进制发送器一同打包，应用共享端无需启动全桌面服务。
set(app_resources "${CMAKE_CURRENT_BINARY_DIR}/AppViewer.rc")
configure_file(apps/Viewer.rc.in "${app_resources}" @ONLY NEWLINE_STYLE CRLF)
# 显示布局由只读检查和受控桌面组件共用。窗口绘制不链接至单窗口共享程序。
add_library(recovery_displays STATIC host/recovery/DisplayTopology.cpp)
target_compile_definitions(recovery_displays PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(recovery_displays PRIVATE /utf-8 /W4 /WX)
target_link_libraries(recovery_displays PUBLIC shcore user32)
add_library(recovery_privacy STATIC host/recovery/CurtainLayer.cpp host/recovery/ProtectionRound.cpp)
target_compile_definitions(recovery_privacy PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(recovery_privacy PRIVATE /utf-8 /W4 /WX)
target_link_libraries(recovery_privacy PUBLIC recovery_displays dwmapi)

set(app_host_sources apps/AppServer.cpp apps/recovery/DevicePairing.cpp apps/ShareWorker.cpp apps/Launcher.cpp apps/LauncherView.cpp
  apps/recovery/RecoveryCheck.cpp apps/guard/GuardReader.cpp apps/guard/GuardClient.cpp
  apps/Launcher.rc "${app_resources}" Packaging/Icon.rc panel/app.manifest)
add_executable(TailRemote.Apps apps/Main.cpp ${app_host_sources} "${guard_rc}")
add_dependencies(TailRemote.Apps TailRemote.Apps.Guard)
# 在链接阶段移除桌面输入和安全序列能力，而不只是依靠运行时分支拦截。
add_library(app_controls OBJECT host/rtc/Session.cpp host/rtc/Input.cpp host/input/Stylus.cpp)
target_compile_definitions(app_controls PRIVATE TAILREMOTE_WINDOW_ONLY=1)
target_include_directories(app_controls PRIVATE ../shared)
target_link_libraries(app_controls PRIVATE rtc)
set(app_host_libs recovery_displays app_controls host comctl32 d2d1 dwrite dwmapi)
target_link_libraries(TailRemote.Apps PRIVATE ${app_host_libs})
tv_add_version_rc(TailRemote.Apps "TailRemote Apps" "TailRemote.Apps" "TailRemote.Apps.exe")

add_executable(tailremote-cli host/cli/CliMain.c)
tv_add_version_rc(tailremote-cli "TailRemote CLI" "tailremote" "tailremote.com")
target_compile_definitions(tailremote-cli PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(tailremote-cli PRIVATE /GS- /utf-8)
target_link_options(tailremote-cli PRIVATE /NODEFAULTLIB /ENTRY:mainCRTStartup /SUBSYSTEM:CONSOLE)
target_link_libraries(tailremote-cli PRIVATE kernel32)
set_target_properties(tailremote-cli PROPERTIES OUTPUT_NAME "tailremote" SUFFIX ".com")

add_custom_target(sync_web ALL
  COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:TailRemote>/Web"
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${CMAKE_CURRENT_SOURCE_DIR}/../web" "$<TARGET_FILE_DIR:TailRemote>/Web")

add_executable(TailRemote.Setup WIN32 Packaging/Icon.rc installer/SetupBootstrap.c installer/LzmaBcj.c installer/TarUnpack.c installer/app.manifest)
tv_add_version_rc(TailRemote.Setup "TailRemote Setup" "TailRemote.Setup" "TailRemote-Setup.exe")
target_compile_options(TailRemote.Setup PRIVATE /O1 /GS- /utf-8)
target_compile_definitions(TailRemote.Setup PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_link_options(TailRemote.Setup PRIVATE /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF=10 /INCREMENTAL:NO)
target_link_libraries(TailRemote.Setup PRIVATE kernel32 user32)

option(TAILREMOTE_HTTP_TESTS "Build isolated raw TCP HTTP contract fixture" OFF)
if(TAILREMOTE_HTTP_TESTS)
  add_executable(tailremote-http-test ../tests/windows/http-test-host.cpp Packaging/Icon.rc)
  target_link_libraries(tailremote-http-test PRIVATE host)
  add_executable(tailremote-pair-tray tests/pair_tray.cpp host/direct/PairTray.cpp panel/app.manifest)
  target_link_libraries(tailremote-pair-tray PRIVATE host comctl32)
endif()

option(TAILREMOTE_BUILD_TESTS "Build Windows unit tests" OFF)
if(TAILREMOTE_BUILD_TESTS)
  enable_testing()
  add_executable(app-share-fixture tests/app_share_fixture.cpp)
  target_compile_options(app-share-fixture PRIVATE /utf-8)
  target_compile_definitions(app-share-fixture PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(app-share-fixture PRIVATE user32 gdi32)
  add_executable(test_app_input tests/test_app_input.cpp apps/AppServer.cpp apps/recovery/DevicePairing.cpp)
  target_link_libraries(test_app_input PRIVATE app_controls host)
  add_dependencies(test_app_input app-share-fixture)
  add_test(NAME test_app_input COMMAND test_app_input $<TARGET_FILE:app-share-fixture>)
  add_test(NAME test_app_retry COMMAND test_app_input $<TARGET_FILE:app-share-fixture> --retry)
  set_tests_properties(test_app_retry PROPERTIES TIMEOUT 15)
  add_test(NAME test_app_takeover COMMAND test_app_input $<TARGET_FILE:app-share-fixture> --takeover)
  add_test(NAME test_app_restore COMMAND test_app_input $<TARGET_FILE:app-share-fixture> --restore)
  add_executable(test_apps_guard tests/test_apps_guard.cpp apps/guard/GuardPipe.cpp apps/guard/GuardReader.cpp)
  target_compile_options(test_apps_guard PRIVATE /utf-8 /W4 /WX)
  target_compile_definitions(test_apps_guard PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(test_apps_guard PRIVATE advapi32)
  add_test(NAME test_app_guard COMMAND test_apps_guard)
  add_executable(test_device_pairing tests/test_device_pairing.cpp apps/recovery/DevicePairing.cpp)
  target_compile_definitions(test_device_pairing PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
  target_compile_options(test_device_pairing PRIVATE /utf-8 /W4 /WX)
  target_link_libraries(test_device_pairing PRIVATE bcrypt)
  find_program(TAILREMOTE_TEST_NODE node)
  if(TAILREMOTE_TEST_NODE)
    add_test(NAME test_app_device_pairing COMMAND "${TAILREMOTE_TEST_NODE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../tests/windows/app_device_pairing.mjs" $<TARGET_FILE:test_device_pairing>)
    set_tests_properties(test_app_device_pairing PROPERTIES TIMEOUT 15)
  endif()
  add_executable(test_recovery_trace tests/test_recovery_trace.cpp)
  target_compile_options(test_recovery_trace PRIVATE /utf-8 /W4 /WX)
  add_test(NAME test_app_recovery_trace COMMAND test_recovery_trace)
  add_executable(test_display_topology tests/test_display_topology.cpp)
  target_compile_options(test_display_topology PRIVATE /utf-8 /W4 /WX)
  target_compile_definitions(test_display_topology PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(test_display_topology PRIVATE recovery_displays)
  add_test(NAME test_app_display_topology COMMAND test_display_topology)
  add_executable(test_curtain_layer tests/test_curtain_layer.cpp)
  target_compile_definitions(test_curtain_layer PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_compile_options(test_curtain_layer PRIVATE /utf-8 /W4 /WX)
  target_link_libraries(test_curtain_layer PRIVATE recovery_privacy ole32)
  add_test(NAME test_app_curtain_layer COMMAND test_curtain_layer)
  add_executable(test_protection_round tests/test_protection_round.cpp)
  target_compile_options(test_protection_round PRIVATE /utf-8 /W4 /WX)
  target_link_libraries(test_protection_round PRIVATE recovery_privacy)
  add_test(NAME test_app_protection_round COMMAND test_protection_round)
  add_test(NAME test_app_workbench COMMAND test_app_input $<TARGET_FILE:app-share-fixture> --workbench)
  add_test(NAME test_app_follow COMMAND test_app_input $<TARGET_FILE:app-share-fixture> --follow)

  add_executable(test_media_clock ../tests/media/media_clock_contract.c)
  target_include_directories(test_media_clock PRIVATE ../shared)
  set_target_properties(test_media_clock PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  target_compile_options(test_media_clock PRIVATE /W4 /WX)
  add_test(NAME test_media_clock COMMAND test_media_clock)

  add_executable(test_json tests/test_json.cpp host/json/Json.cpp)
  target_include_directories(test_json PRIVATE host host/json)
  add_test(NAME test_json COMMAND test_json)

  add_executable(test_capture_fit tests/test_capture_fit.cpp)
  target_include_directories(test_capture_fit PRIVATE host)
  add_test(NAME test_capture_fit COMMAND test_capture_fit)

  add_executable(test_software_pipeline tests/test_software_pipeline.cpp)
  target_link_libraries(test_software_pipeline PRIVATE media gdi32 user32)
  add_test(NAME test_software_pipeline COMMAND test_software_pipeline)

  add_executable(test_hevc_vui tests/test_hevc_vui.cpp)
  target_include_directories(test_hevc_vui PRIVATE host)
  add_test(NAME test_hevc_vui COMMAND test_hevc_vui)

  add_executable(test_encoder_async tests/test_encoder_async.cpp)
  target_link_libraries(test_encoder_async PRIVATE media)
  add_test(NAME test_encoder_async COMMAND test_encoder_async)

  add_executable(test_transfer_path tests/test_transfer_path.cpp)
  target_include_directories(test_transfer_path PRIVATE host)
  add_test(NAME test_transfer_path COMMAND test_transfer_path)

  add_executable(test_miniqr tests/test_miniqr.cpp ../shared/MiniQr.c)
  set_target_properties(test_miniqr PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  add_test(NAME test_miniqr COMMAND test_miniqr)

  add_executable(test_tailopus tests/test_tailopus.cpp ../shared/TailOpus.c)
  set_target_properties(test_tailopus PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  add_test(NAME test_tailopus COMMAND test_tailopus)

  add_executable(test_lzma_bcj tests/test_lzma_bcj.cpp installer/LzmaBcj.c)
  set_target_properties(test_lzma_bcj PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  add_test(NAME test_lzma_bcj COMMAND test_lzma_bcj)

  add_executable(test_tar_unpack tests/test_tar_unpack.cpp installer/TarUnpack.c)
  target_include_directories(test_tar_unpack PRIVATE host)
  target_compile_definitions(test_tar_unpack PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
  target_link_libraries(test_tar_unpack PRIVATE advapi32 bcrypt wtsapi32)
  set_target_properties(test_tar_unpack PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
  add_test(NAME test_tar_unpack COMMAND test_tar_unpack)
  set(Python3_FIND_STRATEGY LOCATION)
  set(Python3_FIND_REGISTRY NEVER)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME test_app_auth COMMAND ${Python3_EXECUTABLE} -B -X utf8
    "${CMAKE_CURRENT_SOURCE_DIR}/../tests/windows/app_sharing_smoke.py"
    $<TARGET_FILE_DIR:TailRemote.Apps> --auth-only)
  add_test(NAME test_app_launcher COMMAND ${Python3_EXECUTABLE} -B -X utf8
    "${CMAKE_CURRENT_SOURCE_DIR}/../tests/windows/app_launcher_smoke.py"
    $<TARGET_FILE_DIR:TailRemote.Apps>)
  add_test(NAME test_app_follow_launcher COMMAND ${Python3_EXECUTABLE} -B -X utf8
    "${CMAKE_CURRENT_SOURCE_DIR}/../tests/windows/app_launcher_smoke.py"
    $<TARGET_FILE_DIR:TailRemote.Apps> --follow)
  add_executable(app-stop-fixture tests/app_stop_fixture.cpp ${app_host_sources})
  target_link_libraries(app-stop-fixture PRIVATE ${app_host_libs})
  add_dependencies(app-stop-fixture app-share-fixture)
  add_test(NAME test_app_stop_timeout COMMAND ${Python3_EXECUTABLE} -B -X utf8
    "${CMAKE_CURRENT_SOURCE_DIR}/../tests/windows/app_launcher_smoke.py"
    $<TARGET_FILE_DIR:app-stop-fixture> $<TARGET_FILE:app-stop-fixture> --stalled)
  # 集成测试使用同一用户的本地 TLS 身份，首次启动时不要并发生成密钥。
  set_tests_properties(test_app_auth test_app_launcher test_app_follow_launcher test_app_stop_timeout PROPERTIES TIMEOUT 60 RESOURCE_LOCK apps_identity)
  if(MSVC)
    add_test(NAME test_app_binary COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_app_binary.py" "${CMAKE_LINKER}" $<TARGET_FILE:TailRemote.Apps>)
  endif()
  add_test(NAME test_package_payload COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_package_payload.py" $<TARGET_FILE:test_lzma_bcj>)

  add_executable(test_wake_on_lan tests/test_wake_on_lan.cpp)
  target_link_libraries(test_wake_on_lan PRIVATE host)
  add_test(NAME test_wake_on_lan COMMAND test_wake_on_lan)

  add_executable(test_direct_network tests/test_direct_network.cpp)
  target_link_libraries(test_direct_network PRIVATE host)
  add_test(NAME test_direct_network COMMAND test_direct_network)

  add_executable(test_input tests/test_input.cpp host/rtc/Input.cpp host/input/Stylus.cpp $<TARGET_OBJECTS:noeh_stubs>)
  target_include_directories(test_input PRIVATE host)
  target_compile_definitions(test_input PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00)
  if(MSVC)
    target_link_options(test_input PRIVATE $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
  endif()
  target_link_libraries(test_input PRIVATE $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> user32 wtsapi32)
  add_test(NAME test_input COMMAND test_input)

  add_executable(test_stylus tests/test_stylus.cpp host/rtc/Input.cpp host/input/Stylus.cpp $<TARGET_OBJECTS:noeh_stubs>)
  target_include_directories(test_stylus PRIVATE host)
  target_compile_definitions(test_stylus PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00)
  if(MSVC)
    target_link_options(test_stylus PRIVATE $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
  endif()
  target_link_libraries(test_stylus PRIVATE $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> user32 wtsapi32)
  add_test(NAME test_stylus COMMAND test_stylus)

  add_executable(test_wheel tests/test_wheel.cpp host/rtc/Input.cpp host/input/Stylus.cpp $<TARGET_OBJECTS:noeh_stubs>)
  target_include_directories(test_wheel PRIVATE host)
  target_compile_definitions(test_wheel PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _WIN32_WINNT=0x0A00)
  if(MSVC)
    target_link_options(test_wheel PRIVATE $<$<NOT:$<CONFIG:Debug>>:/NODEFAULTLIB:libucrt.lib>)
  endif()
  target_link_libraries(test_wheel PRIVATE $<$<NOT:$<CONFIG:Debug>>:ucrt.lib> user32 wtsapi32)
  add_test(NAME test_wheel COMMAND test_wheel)

  add_executable(test_tailnet_serve tests/test_tailnet_serve.cpp host/json/Json.cpp)
  target_include_directories(test_tailnet_serve PRIVATE host host/json)
  add_test(NAME test_tailnet_serve COMMAND test_tailnet_serve)

  add_executable(test_session_bitrate tests/test_session_bitrate.cpp)
  target_link_libraries(test_session_bitrate PRIVATE host)
  add_test(NAME test_session_bitrate COMMAND test_session_bitrate)

  add_executable(test_transfer_download tests/test_transfer_download.cpp)
  target_link_libraries(test_transfer_download PRIVATE host)
  add_test(NAME test_transfer_download COMMAND test_transfer_download)

  add_executable(test_privileged_boundaries tests/test_privileged_boundaries.cpp)
  target_link_libraries(test_privileged_boundaries PRIVATE host)
  add_test(NAME test_privileged_boundaries COMMAND test_privileged_boundaries)

  add_executable(test_firewall_sync tests/test_firewall_sync.cpp)
  target_link_libraries(test_firewall_sync PRIVATE host)
  add_test(NAME test_firewall_sync COMMAND test_firewall_sync)

  add_executable(test_direct_auth tests/test_direct_auth.cpp)
  target_link_libraries(test_direct_auth PRIVATE host)
  add_test(NAME test_direct_auth COMMAND test_direct_auth)

  add_executable(test_peers_auth tests/test_peers_auth.cpp)
  target_link_libraries(test_peers_auth PRIVATE host)
  add_test(NAME test_peers_auth COMMAND test_peers_auth)

  add_executable(test_peer_discovery tests/test_peer_discovery.cpp host/Peer.cpp)
  target_compile_definitions(test_peer_discovery PRIVATE readTailnet=fixtureReadTailnet)
  target_link_libraries(test_peer_discovery PRIVATE host)
  add_test(NAME test_peer_discovery COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_peer_discovery.py" $<TARGET_FILE:test_peer_discovery>)
  set_tests_properties(test_peer_discovery test_peers_auth PROPERTIES RESOURCE_LOCK peer_https)


  add_executable(test_wgc_seh tests/test_wgc_seh.cpp)
  target_link_libraries(test_wgc_seh PRIVATE media)
  add_test(NAME test_wgc_seh COMMAND test_wgc_seh)

  add_executable(test_wgc_bridge tests/test_wgc_bridge.cpp)
  target_link_libraries(test_wgc_bridge PRIVATE media)
  add_test(NAME test_wgc_bridge COMMAND test_wgc_bridge)

  add_executable(test_desktop_rotation tests/test_desktop_rotation.cpp)
  target_link_libraries(test_desktop_rotation PRIVATE media)
  add_test(NAME test_desktop_rotation COMMAND test_desktop_rotation)

  if(MSVC)
    foreach(_tv_test test_json test_capture_fit test_software_pipeline test_hevc_vui test_encoder_async test_transfer_path test_miniqr test_tailopus test_lzma_bcj test_tar_unpack test_wake_on_lan test_direct_network test_input test_stylus test_wheel test_tailnet_serve test_session_bitrate test_transfer_download test_privileged_boundaries test_firewall_sync test_direct_auth test_peers_auth test_peer_discovery test_wgc_seh test_wgc_bridge test_desktop_rotation)
      target_compile_options(${_tv_test} PRIVATE /utf-8)
    endforeach()
  endif()
endif()
