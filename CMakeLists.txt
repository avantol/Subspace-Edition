cmake_minimum_required(VERSION 3.22 FATAL_ERROR)
#------------------------------------------------------------------------------#
#
#   JS8Call Build:
#
#     1) mkdir build
#     2) cd build
#     3) cmake ..
#     4) make
#
#     For subsequent builds, just skip directly to step 4.
#
#------------------------------------------------------------------------------#

#------------------------------------------------------------------------------#
# Policies; add to this list as required:
#
#  - CMP0167: Require a Boost 1.70+ installation, with cmake support.
#  - CMP0177: DESTINATION paths are normalized.
#------------------------------------------------------------------------------#

foreach(policy CMP0167 CMP0177)
  if(POLICY ${policy})
    cmake_policy(SET ${policy} NEW)
  endif()
endforeach()

#------------------------------------------------------------------------------#
# Configuration defaults that we allow to be overridden on the cmake
# command line.
#------------------------------------------------------------------------------#

if (NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if (NOT CMAKE_PREFIX_PATH)
  set(CMAKE_PREFIX_PATH ${CMAKE_SOURCE_DIR}/../js8libs)
endif()

#------------------------------------------------------------------------------#
# Configuration defaults that we don't allow to be overridden.
#------------------------------------------------------------------------------#

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)
set(CMAKE_OSX_DEPLOYMENT_TARGET 12.0)

#------------------------------------------------------------------------------#
# Project
#------------------------------------------------------------------------------#

project(
  JS8Call
  VERSION   2.5.0
  LANGUAGES C CXX
)

set(PROJECT_VENDOR "WM8Q apps")
set(PROJECT_CONTACT "subs.avantol@xoxy.net")
set(PROJECT_COPYRIGHT "Copyright (C) 2001-2018 by Joe Taylor, K1JT, (C) 2018 by Jordan Sherer, KN4CRD, (C) of contributed work is owned by individual contributors, (C) 2026 John A. van Tol")
set(PROJECT_HOMEPAGE https://github.com/avantol/Subspace-Edition)
set(PROJECT_SUMMARY_DESCRIPTION "${PROJECT_NAME} - Digital Modes for Weak Signal Communications in Amateur Radio.")
set(PROJECT_DESCRIPTION "${PROJECT_SUMMARY_DESCRIPTION}
 ${PROJECT_NAME} is a computer program designed to facilitate amateur radio communication using very weak signals.")

#------------------------------------------------------------------------------#
# Add our own CMake modules.
#------------------------------------------------------------------------------#

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/CMake/Modules")

#------------------------------------------------------------------------------#
# CMake Script Includes
#------------------------------------------------------------------------------#

include(CheckTypeSize)
include(CheckSymbolExists)
include(CMakeDependentOption)
include(GenerateExportHeader)
include(GNUInstallDirs)
include(VersionCompute)

#------------------------------------------------------------------------------#
# Options and features. Some of these directly affect compilation by being
# define in wsjtx_config.h.in, which makes them available to the C/C++
# preprocessor.
#------------------------------------------------------------------------------#

option(WSJT_QDEBUG_TO_FILE     "Redirect Qt debugging messages to a trace file.")
option(WSJT_HAMLIB_TRACE       "Debugging option that turns on minimal Hamlib internal diagnostics.")
option(WSJT_RIG_NONE_CAN_SPLIT "Allow split operation with \"None\" as rig.")

cmake_dependent_option(
  WSJT_HAMLIB_VERBOSE_TRACE
  "Debugging option that turns on full Hamlib internal diagnostics."
  OFF
  WSJT_HAMLIB_TRACE
  OFF)

cmake_dependent_option(
  WSJT_QDEBUG_IN_RELEASE
  "Leave Qt debugging statements in Release configuration."
  OFF
  "NOT (CMAKE_BUILD_TYPE STREQUAL Debug)"
  OFF)

cmake_dependent_option(
  WSJT_ENABLE_EXPERIMENTAL_FEATURES
  "Enable features not fully ready for public releases."
  ON
  "CMAKE_BUILD_TYPE STREQUAL Debug"
  OFF)

#------------------------------------------------------------------------------#
# Ensure we have required library dependencies; we'll need headers from the
# Boost and FFTW3 libraries.
#------------------------------------------------------------------------------#

find_package(Boost 1.74 REQUIRED)
find_package(FFTW3      REQUIRED COMPONENTS single threads)
find_package(Hamlib     REQUIRED)
find_package(Qt6    6.4 REQUIRED COMPONENTS Network SerialPort Sql Widgets)

include_directories(${Boost_INCLUDE_DIRS})
include_directories(${FFTW3_INCLUDE_DIRS})

#------------------------------------------------------------------------------#
# OSX requires an icon file resource.
#------------------------------------------------------------------------------#

if (APPLE)
  set(ICON_FILE ${CMAKE_PROJECT_NAME}.icns)
  set(ICON_SRCS
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_16x16.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_16x16@2x.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_32x32.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_32x32@2x.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_128x128.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_128x128@2x.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_256x256.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_256x256@2x.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_512x512.png
    icons/Darwin/${CMAKE_PROJECT_NAME}.iconset/icon_512x512@2x.png
  )
  add_custom_command(
    OUTPUT ${ICON_FILE}
    COMMAND iconutil -c icns --output "${CMAKE_BINARY_DIR}/${ICON_FILE}" "${CMAKE_SOURCE_DIR}/icons/Darwin/${CMAKE_PROJECT_NAME}.iconset"
    DEPENDS ${ICON_SRCS}
    COMMENT "Building Icons"
  )
  set_source_files_properties(${ICON_FILE} PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
endif (APPLE)

#------------------------------------------------------------------------------#
# Create a target that's the same as our project name; that'll be our
# created executable.
#------------------------------------------------------------------------------#

set(TARGET ${PROJECT_NAME})

qt_add_executable(${TARGET} MACOSX_BUNDLE WIN32 ${ICON_FILE})

#------------------------------------------------------------------------------#
# OSX requires a number of settings in the plist file.
#------------------------------------------------------------------------------#

set_target_properties(
  ${TARGET} PROPERTIES
  MACOSX_BUNDLE_INFO_PLIST             "${CMAKE_CURRENT_SOURCE_DIR}/Darwin/Info.plist.in"
  MACOSX_BUNDLE_INFO_STRING            "Subspace Edition facilitates amateur radio communication using very weak signals.."
  MACOSX_BUNDLE_ICON_FILE              "${ICON_FILE}"
  MACOSX_BUNDLE_BUNDLE_VERSION         "${wsjtx_VERSION}"
  MACOSX_BUNDLE_SHORT_VERSION_STRING   "${wsjtx_SHORT_VERSION}"
  # CFBundleName drives the macOS app menu title (e.g. "About <Name>",
  # "Quit <Name>", "Hide <Name>") and must be <=16 chars. Keep the
  # executable name as PROJECT_NAME so the binary inside Contents/MacOS
  # stays JS8Call (matches Linux/Windows artifacts), but override the
  # bundle name for the user-facing menu.
  MACOSX_BUNDLE_BUNDLE_NAME            "Subspace Edition"
  MACOSX_BUNDLE_BUNDLE_EXECUTABLE_NAME "${PROJECT_NAME}"
  MACOSX_BUNDLE_COPYRIGHT              "${PROJECT_COPYRIGHT}"
  MACOSX_BUNDLE_GUI_IDENTIFIER          "com.js8ss.subspace"
)

#------------------------------------------------------------------------------#
# Set CMAKE_BUILD to 1 globally for use by things that need to know
# they're being compiled under cmake, then preprocess and precompile
# the configuration header.
#------------------------------------------------------------------------------#

target_compile_definitions(${TARGET} PRIVATE CMAKE_BUILD)

configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/JS8_Include/wsjtx_config.h.in"
  "${CMAKE_CURRENT_BINARY_DIR}/wsjtx_config.h"
)

target_precompile_headers(
  ${TARGET} PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}/wsjtx_config.h
)

#------------------------------------------------------------------------------#
# Source files common to all platforms.
#------------------------------------------------------------------------------#

target_sources(
  ${TARGET} PRIVATE
  vendor/sqlite3/sqlite3.c
  vendor/qrcodegen/qrcodegen.cpp
  JS8_Audio/AudioDevice.cpp
  JS8_Audio/AudioDeviceWatch.cpp
  JS8_Audio/NotificationAudio.cpp
  JS8_Audio/SoundInput.cpp
  JS8_Audio/SoundOutput.cpp
  JS8_Audio/miniaudio_impl.cpp
  JS8_JSC/JSC.cpp
  JS8_JSC/JSC_checker.cpp
  JS8_JSC/JSC_list.cpp
  JS8_JSC/JSC_map.cpp
  JS8_Logbook/ADIF.cpp
  JS8_Logbook/CountryDat.cpp
  JS8_Logbook/CountriesWorked.cpp
  JS8_Logbook/LogBook.cpp
  JS8_Main/AprsInboundRelay.cpp
  JS8_Main/APRSISClient.cpp
  JS8_Main/AttenuationSlider.cpp
  JS8_Main/Bands.cpp
  JS8_Main/CallsignValidator.cpp
  JS8_Main/CandidateKeyFilter.cpp
  JS8_Main/ChunkedArq.cpp
  JS8_Main/CPlotter.cpp
  JS8_Main/DriftingDateTime.cpp
  JS8_Main/FileTransfer.cpp
  JS8_Main/NativeBinary.cpp
  JS8_Main/Flatten.cpp
  JS8_Main/ForeignKeyDelegate.cpp
  JS8_Main/FrequencyLineEdit.cpp
  JS8_Main/FrequencyList.cpp
  JS8_Main/Geodesic.cpp
  JS8_Main/HelpTextWindow.cpp
  JS8_Main/IARURegions.cpp
  JS8_Main/Inbox.cpp
  JS8_Main/JS8MessageBox.cpp
  JS8_Main/Message.cpp
  JS8_Main/MessageClient.cpp
  JS8_Main/MessageError.cpp
  JS8_Main/MessageServer.cpp
  JS8_Main/MetaDataRegistry.cpp
  JS8_Main/MultiSettings.cpp
  JS8_Main/RDP.cpp
  JS8_Main/StationList.cpp
  JS8_Main/StoragePathMigration.cpp
  JS8_Main/StoragePaths.cpp
  JS8_Main/TxLoop.cpp
  JS8_Main/WF.cpp
  JS8_Main/fileutils.cpp
  JS8_Main/CrashHandler.cpp
  JS8_Main/main.cpp
  JS8_Main/Modes.cpp
  JS8_Main/ProcessThread.cpp
  JS8_Main/qt_helpers.cpp
  JS8_Main/Radio.cpp
  JS8_Main/RadioMetaType.cpp
  JS8_Main/revision_utils.cpp
  JS8_Main/SelfDestructMessageBox.cpp
  JS8_Main/SignalMeter.cpp
  JS8_Main/TraceFile.cpp
  JS8_Main/TransmitTextEdit.cpp
  JS8_Main/TwoPhaseSignal.cpp
  JS8_Main/Varicode.cpp
  JS8_Mainwindow/buildQueryMenu.cpp
  JS8_Mainwindow/checkVersion.cpp
  JS8_Mainwindow/chunkedArqHooks.cpp
  JS8_Mainwindow/dataSink.cpp
  JS8_Mainwindow/displayBandActivity.cpp
  JS8_Mainwindow/displayCallActivity.cpp
  JS8_Mainwindow/initializeDummyData.cpp
  JS8_Mainwindow/initializeGroupMessage.cpp
  JS8_Mainwindow/networkMessage.cpp
  JS8_Mainwindow/processBufferedActivity.cpp
  JS8_Mainwindow/processCommandActivity.cpp
  JS8_Mainwindow/processDecodeEvent.cpp
  JS8_Mainwindow/processRxActivity.cpp
  JS8_Mainwindow/reachExecutor.cpp
  JS8_Mainwindow/UI_Constructor.cpp
  JS8_Mode/DecodedText.cpp
  JS8_Mode/Detector.cpp
  JS8_Mode/FrequencyTracker.cpp
  JS8_Mode/JS8.cpp
  JS8_Mode/JS8Submode.cpp
  JS8_Mode/Modulator.cpp
  JS8_Network/NetworkServerLookup.cpp
  JS8_Network/MqttClient.cpp
  JS8_Network/PSKReporter.cpp
  JS8_Network/SpotClient.cpp
  JS8_Network/TCPClient.cpp
  JS8_Network/RemoteServer.cpp
  JS8_Transceiver/DXLabSuiteCommanderTransceiver.cpp
  JS8_Transceiver/EmulateSplitTransceiver.cpp
  JS8_Transceiver/HamlibTransceiver.cpp
  JS8_Transceiver/HRDTransceiver.cpp
  JS8_Transceiver/PollingTransceiver.cpp
  JS8_Transceiver/Transceiver.cpp
  JS8_Transceiver/TransceiverBase.cpp
  JS8_Transceiver/TransceiverFactory.cpp
  JS8_UDP/NetworkMessage.cpp
  JS8_UDP/WSJTXMessageClient.cpp
  JS8_UDP/WSJTXMessageMapper.cpp
  JS8_UI/Configuration.cpp
  JS8_UI/About.cpp
  JS8_UI/LogQSO.cpp
  JS8_UI/SpotMapGeoData.cpp
  JS8_UI/SpotMapWindow.cpp
  JS8_UI/ArqMonitorWindow.cpp
  JS8_UI/StationMonitorWindow.cpp
  JS8_Main/ArqMonitor.cpp
  JS8_Main/GridDb.cpp
  JS8_Main/IntelMiner.cpp
  JS8_UI/mainwindow.cpp
  JS8_UI/ICS213Dialog.cpp
  JS8_UI/ICS213Dialog.h
  JS8_UI/ICS213Dialog.ui
  JS8_UI/MessageReplyDialog.cpp
  JS8_UI/MessagePanel.cpp
  JS8_UI/SpeechBalloon.cpp
  JS8_UI/WideGraph.cpp
  JS8_UI/WsjtxImport.cpp
  JS8_UI/WsjtxImport.h
  JS8_UI/RemoteDialog.cpp
  JS8_UI/RemoteDialog.h
  JS8_Widgets/BandActivityMessageDelegate.cpp
  JS8_Widgets/CheckableItemComboBox.cpp
  JS8_Widgets/LazyFillComboBox.cpp
)

#------------------------------------------------------------------------------#
# Link libraries common to all platforms.
#------------------------------------------------------------------------------#

target_link_libraries(
  ${TARGET} PRIVATE
  ${FFTW3_LIBRARIES}
  Hamlib::Hamlib
  Qt::Network
  Qt::SerialPort
  Qt::Sql
  Qt::Widgets
)

# Windows: link dbghelp for crash handler mini-dump support,
# winmm for PlaySound (notification audio, Build 123), and ole32 for
# miniaudio's WASAPI backend (Build 139, foundation for Qt6Multimedia
# replacement).
if(WIN32)
  target_link_libraries(${TARGET} PRIVATE dbghelp winmm ole32)
endif()

# miniaudio platform backends. Pulse/ALSA on Linux are loaded via
# dlopen() at runtime, so we only need libdl + libm + pthread here.
if(APPLE)
  find_library(COREAUDIO_LIBRARY    CoreAudio    REQUIRED)
  find_library(AUDIOTOOLBOX_LIBRARY AudioToolbox REQUIRED)
  find_library(AUDIOUNIT_LIBRARY    AudioUnit    REQUIRED)
  target_link_libraries(${TARGET} PRIVATE
    ${COREAUDIO_LIBRARY}
    ${AUDIOTOOLBOX_LIBRARY}
    ${AUDIOUNIT_LIBRARY}
  )
elseif(UNIX AND NOT WIN32)
  target_link_libraries(${TARGET} PRIVATE pthread dl m)
endif()

#------------------------------------------------------------------------------#
# FT2 Mode Support (C++ port — Fortran removed)
#------------------------------------------------------------------------------#

option(ENABLE_FT2 "Enable FT2 mode (C++ DSP, no Fortran required)" ON)

if(ENABLE_FT2)
  target_sources(${TARGET} PRIVATE
    JS8_Mode/DecodeFT2.cpp
    JS8_Mode/FT2OnsetDetector.cpp
    JS8_Mode/SubspacePreamble.cpp
    JS8_Mode/ft2_impl.cpp
    JS8_Mode/ft2_ldpc.cpp
    JS8_Mode/ft2_modem.cpp
  )
  target_compile_definitions(${TARGET} PRIVATE JS8_ENABLE_FT2=1)
  message(STATUS "FT2/Subspace mode enabled (C++ decoder port)")
endif()

#------------------------------------------------------------------------------#
# JTTY (WSJT-X 3.2 keyboard mode) — C++ port of WSJT-X lib/jtty, experimental.
# ON since Build 502. The Fortran reference is no longer vendored (removed
# 2026-10-19); upstream's tags hold it, and docs/jtty-reference/ keeps the
# specification, test material and the upstream diff notes.
#------------------------------------------------------------------------------#

# [Build 502, operator 2026-10-18] ON: JTTY ships on every platform.
# [operator 2026-10-21] JTTY is permanent: OFF is no longer compiled or
# tested anywhere (CI always passes ON) and is unsupported.
option(ENABLE_JTTY "Enable JTTY receive/transmit support (C++ port, experimental)" ON)

if(ENABLE_JTTY AND NOT ENABLE_FT2)
  message(FATAL_ERROR "ENABLE_JTTY requires ENABLE_FT2: the JTTY receiver reads the Subspace L2 audio ring")
endif()

if(ENABLE_JTTY)
  target_sources(${TARGET} PRIVATE
    JS8_Mode/jtty_modem.cpp
    JS8_Mode/jtty_receiver.cpp
    JS8_Mode/jtty_source.cpp
    JS8_Mode/jtty_tbcc.cpp
  )
  target_compile_definitions(${TARGET} PRIVATE JS8_ENABLE_JTTY=1)
  message(STATUS "JTTY support enabled (C++ port, experimental)")
endif()

#------------------------------------------------------------------------------#
# Resources for country data and eclipse dates, used by the log book and the
# PSK reporter, respectively.
#------------------------------------------------------------------------------#

# [BUILD 341 ctyRes] BASE strips the directory from the resource
# alias. Without it (Qt 6.4-compat change, PREFIX "/" added) these
# landed at :/JS8_Include/cty.dat while LogBook opens :/cty.dat and
# PSKReporter opens :/eclipse.txt — both opens failed SILENTLY, the
# country table stayed empty, and every spots-map hover lookup
# returned the filtered-out "where?" placeholder (operator-observed:
# grid shown, country never).
qt_add_resources(
  ${TARGET} "data"
  PREFIX "/"
  BASE JS8_Include
  FILES
  JS8_Include/cty.dat
  JS8_Include/eclipse.txt
)

#------------------------------------------------------------------------------#
# GPLv3 license text, compiled in so Help | License can DISPLAY it.
# GPLv3 section 4 requires giving recipients a copy of the License along
# with the Program -- a hyperlink is not a copy. A file beside the
# executable does not satisfy it for the Store build either: MSIX
# installs to C:\Program Files\WindowsApps\<package>, which is
# ACL-locked, so the user cannot browse to it. Compiled in, the text
# reaches the user in every packaging format (Store, Inno, .deb, Raspi).
#------------------------------------------------------------------------------#

#------------------------------------------------------------------------------#
# [phone remote, operator 2026-10-21] The page the phone remote serves
# (JS8_Network/RemoteServer): :/remote/index.html, remote.js, remote.css.
#------------------------------------------------------------------------------#

qt_add_resources(
  ${TARGET} "remote"
  PREFIX "/remote"
  BASE JS8_UI/remote
  FILES
  JS8_UI/remote/index.html
  JS8_UI/remote/remote.js
  JS8_UI/remote/remote.css
  JS8_UI/remote/manifest.webmanifest
  JS8_UI/remote/favicon-32.png
  JS8_UI/remote/icon-192.png
  JS8_UI/remote/icon-512.png
  JS8_UI/remote/apple-touch-icon.png
)

qt_add_resources(
  ${TARGET} "license"
  PREFIX "/"
  FILES
  LICENSE
)

#------------------------------------------------------------------------------#
# Up and down arrow image resources, used in the main window by the
# frequency controls.
#------------------------------------------------------------------------------#

qt_add_resources(
  ${TARGET} "images"
  PREFIX   "/images"
  FILES
  artwork/up.png
  artwork/down.png
  artwork/down-black.png
  Tranya.JPG
)

#------------------------------------------------------------------------------#
# Waterfall palette resources.
#------------------------------------------------------------------------------#

qt_add_resources(
  ${TARGET} "palettes"
  BASE      "Palettes"
  PREFIX   "/Palettes"
  FILES
  Palettes/Banana.pal
  Palettes/Blue1.pal
  Palettes/Blue2.pal
  Palettes/Blue3.pal
  Palettes/Brown.pal
  Palettes/Cyan1.pal
  Palettes/Cyan2.pal
  Palettes/Cyan3.pal
  Palettes/Default.pal
  Palettes/Digipan.pal
  Palettes/Fldigi.pal
  Palettes/Gray1.pal
  Palettes/Gray2.pal
  Palettes/Green1.pal
  Palettes/Green2.pal
  Palettes/Jungle.pal
  Palettes/Linrad.pal
  Palettes/Negative.pal
  Palettes/Orange.pal
  Palettes/Pink.pal
  Palettes/Rainbow.pal
  Palettes/Scope.pal
  Palettes/Sunburst.pal
  Palettes/VK4BDJ.pal
  Palettes/YL2KF.pal
  Palettes/Yellow1.pal
  Palettes/Yellow2.pal
  Palettes/ZL1FZ.pal
)

#------------------------------------------------------------------------------#
# Compiler setup. OSX will by default choose the correct compiler flags;
# on other platforms we'll probably need to expand on this by platform.
#------------------------------------------------------------------------------#

set (CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -Wall -Wextra")
set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -fexceptions -frtti")

#------------------------------------------------------------------------------#
# [asan] Diagnostic build: AddressSanitizer + UndefinedBehaviorSanitizer.
# OFF by default -- never in a release build.
#
#   cmake -S . -B build-asan -DENABLE_ASAN=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
#   cmake --build build-asan -j$(nproc)
#
# Use a SEPARATE build directory: the flags differ from the release
# build and mixing them in one tree causes confusing partial rebuilds.
#
# The binary marks itself -- JS8_ASAN_BUILD makes program_title() append
# " ASAN" -- so an instrumented build can never be mistaken for a normal
# one in the window title.
#
# COST: roughly 2x CPU and 2-3x RSS. That matters here, because the
# Subspace scanner already saturates a core on the bench Mini, and a
# build that cannot keep up with real-time decode may not reproduce
# the behaviour being investigated.
#------------------------------------------------------------------------------#

option(ENABLE_ASAN "Build with Address/UB sanitizers (diagnostic only)" OFF)

if (ENABLE_ASAN)
  message(STATUS "ASAN build: address + undefined sanitizers ENABLED")
  # TARGET-scoped on purpose. add_compile_options()/add_link_options()
  # only affect targets created AFTER the call, and this block sits far
  # below add_executable() -- using them produced a binary with the ASAN
  # title marker but NO instrumentation at all (verified 2026-09-10:
  # zero __asan symbols, no libasan linked). target_* applies to an
  # already-defined target, so it cannot fail that way.
  target_compile_options(${TARGET} PRIVATE
    -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(${TARGET} PRIVATE -fsanitize=address,undefined)
  target_compile_definitions(${TARGET} PRIVATE JS8_ASAN_BUILD)
endif ()

#------------------------------------------------------------------------------#
# In order to execute the macdeployqt and windeployqt commands, we'll need
# to know where they live, which is the same location as the qmake binary.
#------------------------------------------------------------------------------#

get_target_property(QMAKE_EXECUTABLE Qt::qmake IMPORTED_LOCATION)
get_filename_component(QT_BIN_DIR "${QMAKE_EXECUTABLE}" DIRECTORY)

#------------------------------------------------------------------------------#
# On OSX, all we have to do at this point is deploy in overwrite mode to
# have all the needed library dependencies injected into the target.
#------------------------------------------------------------------------------#

if (APPLE)
  find_program(MACDEPLOYQT macdeployqt HINTS "${QT_BIN_DIR}")
  add_custom_command(
    TARGET ${TARGET}
    POST_BUILD
    COMMAND "${MACDEPLOYQT}"
      "$<TARGET_FILE_DIR:${TARGET}>/../.."
      -always-overwrite
    COMMENT "Running macdeployqt..."
  )
endif (APPLE)

#------------------------------------------------------------------------------#
# On Windows, we want to conditionally enable OmniRig, as frankly, it's at
# present got a foot in the grave and another on a banana peel, we we must
# be prepared to eliminate the integration if nothing changes for the better.
#------------------------------------------------------------------------------#

if (WIN32)

  option(ENABLE_OMNIRIG "Enable OmniRig COM integration" OFF)

  if (ENABLE_OMNIRIG)
    include(QtAxMacros)
    find_package(Qt6 REQUIRED COMPONENTS AxContainer AxServer)
    find_program(DUMPCPP dumpcpp HINTS "${QT_BIN_DIR}")
    execute_process(
      COMMAND "${DUMPCPP}" -getfile {4FE359C5-A58F-459D-BE95-CA559FB4F270}
      OUTPUT_VARIABLE AXSERVER
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
    )
    string(STRIP "${AXSERVER}" AXSERVER)
    if (AXSERVER)
      string(REPLACE "\"" "" AXSERVER "${AXSERVER}")
      file(TO_CMAKE_PATH "${AXSERVER}" AXSERVERSRCS)

      wrap_ax_server(GENAXSRCS "${AXSERVERSRCS}")

      target_compile_definitions(${TARGET}
        PRIVATE ENABLE_OMNIRIG=$<BOOL:${ENABLE_OMNIRIG}>
      )

      target_sources(${TARGET} PRIVATE
        JS8_Deprecated/OmniRigTransceiver.cpp
        ${GENAXSRCS}
      )

      target_link_libraries(${TARGET} PRIVATE
        Qt::AxContainer
        Qt::AxServer
      )
    else()
      message(STATUS "OmniRig not installed; skipping OmniRig integration.")
    endif()
  endif()

  # Windows icons require an RC file.

  target_sources(${TARGET} PRIVATE JS8_Include/wsjtx.rc)

  # Find the windeployqt command and run it against the generated binary,
  # which should handle all the gnarly bits.

  find_program(WINDEPLOYQT NAMES windeployqt HINTS "${QT_BIN_DIR}")
  add_custom_command(
    TARGET ${TARGET}
    POST_BUILD
    COMMAND "${WINDEPLOYQT}" "$<TARGET_FILE_DIR:${TARGET}>"
    --libdir JS8Call
    --plugindir JS8Call
    --no-translations
    COMMENT "Running windeployqt..."
  )
endif (WIN32)

#------------------------------------------------------------------------------#
