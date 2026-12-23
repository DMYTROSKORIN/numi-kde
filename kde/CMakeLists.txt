cmake_minimum_required(VERSION 3.24)

project(numi-kde-native VERSION 0.1.91 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

include(GNUInstallDirs)

find_package(Qt6 6.6 REQUIRED COMPONENTS Core DBus Gui Widgets Network Qml Quick QuickControls2 Concurrent Test)
find_package(PkgConfig REQUIRED)
pkg_check_modules(QALCULATE REQUIRED libqalculate)
find_package(KF6WindowSystem REQUIRED)
find_package(KF6Config REQUIRED)
find_package(KF6DBusAddons REQUIRED)
find_package(KF6Notifications REQUIRED)
find_package(KF6GlobalAccel QUIET)

# Reverse-DNS application id: desktop file, AppStream id, icon name and
# Wayland app_id (via QGuiApplication::desktopFileName) all use it.
set(NUMI_KDE_APP_ID "online.skorin.numi-kde")

qt_policy(SET QTP0001 NEW)
qt_policy(SET QTP0004 NEW)

# ── Calculation engine (separate process) ────────────────────────────────────
# libqalculate is hosted by numi-kde-engine; the GUI never links it. A stuck
# or crashed calculation is contained to the child and it is respawned.
qt_add_executable(numi-kde-engine
  src/engine/enginemain.cpp
  src/engineprotocol.cpp
  src/engineprotocol.h
  src/lineresult.h
  src/qalcbridge.cpp
  src/qalcbridge.h
  src/syntaxhighlighter.cpp
  src/syntaxhighlighter.h
)
target_include_directories(numi-kde-engine PRIVATE src ${QALCULATE_INCLUDE_DIRS})
target_link_libraries(numi-kde-engine PRIVATE Qt6::Core Qt6::Network Qt6::Concurrent ${QALCULATE_LIBRARIES})
target_compile_definitions(numi-kde-engine PRIVATE NUMI_KDE_VERSION="${PROJECT_VERSION}")
set_target_properties(numi-kde-engine PROPERTIES AUTOMOC ON)

qt_add_executable(numi-kde
  src/main.cpp
  src/documentmodel.cpp
  src/documentmodel.h
  src/engineclient.cpp
  src/engineclient.h
  src/engineprotocol.cpp
  src/engineprotocol.h
  src/lineresult.h
  src/shortcutmanager.cpp
  src/shortcutmanager.h
  src/updatechecker.cpp
  src/updatechecker.h
  src/kwinrulemanager.cpp
  src/kwinrulemanager.h
  src/windowmemory.cpp
  src/windowmemory.h
)
add_dependencies(numi-kde numi-kde-engine)

set_source_files_properties(resources/numi-kde.png PROPERTIES QT_RESOURCE_ALIAS numi-kde.png)
set_source_files_properties(resources/numi-kde-tray.png PROPERTIES QT_RESOURCE_ALIAS numi-kde-tray.png)
set_source_files_properties(resources/numi-kde-tray-light.png PROPERTIES QT_RESOURCE_ALIAS numi-kde-tray-light.png)

qt_add_resources(numi-kde "icons"
  PREFIX "/icons"
  FILES
    resources/numi-kde.png
    resources/numi-kde-tray.png
    resources/numi-kde-tray-light.png
)

qt_add_qml_module(numi-kde
  URI NumiKde
  VERSION 1.0
  QML_FILES
    qml/Main.qml
    qml/DocumentPage.qml
    qml/EditorPane.qml
    qml/ResultsPane.qml
    qml/SettingsPane.qml
    qml/SettingsWindow.qml
    qml/HistoryPane.qml
)

target_link_libraries(numi-kde
  PRIVATE
    Qt6::Core
    Qt6::DBus
    Qt6::Gui
    Qt6::Widgets
    Qt6::Network
    Qt6::Concurrent
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2
    KF6::WindowSystem
    KF6::ConfigCore
    KF6::DBusAddons
    KF6::Notifications
)
target_compile_definitions(numi-kde PRIVATE
  NUMI_KDE_VERSION="${PROJECT_VERSION}"
  NUMI_KDE_APP_ID="${NUMI_KDE_APP_ID}"
  NUMI_KDE_LIBEXECDIR="${CMAKE_INSTALL_FULL_LIBEXECDIR}"
)

if(KF6GlobalAccel_FOUND)
  target_link_libraries(numi-kde PRIVATE KF6::GlobalAccel)
  target_compile_definitions(numi-kde PRIVATE NUMI_KDE_HAVE_GLOBAL_ACCEL=1)
endif()

# ── Static Analysis via Semgrep ──────────────────────────────────────────────
find_program(SEMGREP_BIN semgrep)
if(SEMGREP_BIN)
  add_custom_target(semgrep-check
    # Project rules only: the online registry (--config auto) made the build
    # depend on network access and on rule sets that change under us.
    COMMAND ${SEMGREP_BIN} scan --config ${CMAKE_SOURCE_DIR}/../.semgrep.yml --error --timeout 60 --exclude "build*" --exclude "third_party" ${CMAKE_SOURCE_DIR}/..
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/..
    COMMENT "Running Semgrep static analysis..."
  )
  add_dependencies(numi-kde semgrep-check)
endif()

install(TARGETS numi-kde RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS numi-kde-engine RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR})
install(FILES resources/${NUMI_KDE_APP_ID}.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES resources/${NUMI_KDE_APP_ID}.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
# The original Numi-KDE logo, pre-rendered from resources/numi-kde.png into
# every hicolor size Plasma asks for (menus, task manager, notifications).
install(DIRECTORY resources/icons/hicolor
  DESTINATION ${CMAKE_INSTALL_DATADIR}/icons
)
install(FILES resources/numi-kde.notifyrc
  DESTINATION ${CMAKE_INSTALL_DATADIR}/knotifications6
)
# Public half of the release signing key: lets the update helper and install.sh
# verify every RPM they are about to install.
install(FILES ../packaging/RPM-GPG-KEY-numi-kde
  DESTINATION /etc/pki/rpm-gpg
)
# KWin script: remembers window positions on Wayland (see resources/kwin-script/contents/code/main.js)
install(DIRECTORY resources/kwin-script/
  DESTINATION ${CMAKE_INSTALL_DATADIR}/kwin/scripts/numi-kde-window-memory
)
install(FILES ../LICENSE ../NOTICE
  DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/numi-kde
)
install(PROGRAMS resources/numi-kde-install-update.sh
  DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}
  RENAME numi-kde-install-update
)
install(FILES resources/online.skorin.numi-kde-update.policy
  DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions
)

# ── Math test suite ──────────────────────────────────────────────────────────
enable_testing()

add_executable(numi-kde-tests
  tests/qalc_test.cpp
  src/documentmodel.cpp
  src/engineclient.cpp
  src/engineprotocol.cpp
  src/qalcbridge.cpp
  src/syntaxhighlighter.cpp
  src/kwinrulemanager.cpp
  src/windowmemory.cpp
)
add_dependencies(numi-kde-tests numi-kde-engine)   # DocumentModel/engine suites spawn it from the build dir
target_include_directories(numi-kde-tests PRIVATE src ${QALCULATE_INCLUDE_DIRS})
target_link_libraries(numi-kde-tests
  PRIVATE
    Qt6::Core
    Qt6::DBus
    Qt6::Gui
    Qt6::Network
    Qt6::Concurrent
    Qt6::Widgets
    Qt6::Test
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2
    KF6::WindowSystem
    KF6::ConfigCore
    ${QALCULATE_LIBRARIES}
)
target_compile_definitions(numi-kde-tests PRIVATE
  NUMI_KDE_QML_DIR="${CMAKE_CURRENT_SOURCE_DIR}/qml"
  NUMI_KDE_APP_ID="${NUMI_KDE_APP_ID}"
  NUMI_KDE_KWIN_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/resources/kwin-script/contents/code/main.js"
  NUMI_KDE_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
  NUMI_KDE_LIBEXECDIR="${CMAKE_INSTALL_FULL_LIBEXECDIR}"
)

# -DNUMI_KDE_TSAN=ON builds the test binary with ThreadSanitizer (CI job).
option(NUMI_KDE_TSAN "Build numi-kde-tests with ThreadSanitizer" OFF)
if(NUMI_KDE_TSAN)
  target_compile_options(numi-kde-tests PRIVATE -fsanitize=thread -g -O1)
  target_link_options(numi-kde-tests PRIVATE -fsanitize=thread)
endif()
set_target_properties(numi-kde-tests PROPERTIES
  AUTOMOC ON
)

add_test(NAME qalc-math COMMAND numi-kde-tests qalc)
add_test(NAME documentmodel COMMAND numi-kde-tests documentmodel)
add_test(NAME editor-keyhandlers COMMAND numi-kde-tests editor)
add_test(NAME kwinrules COMMAND numi-kde-tests kwinrules)
add_test(NAME kwinscript-dbus COMMAND numi-kde-tests kwinscript)
add_test(NAME golden COMMAND numi-kde-tests golden)
# Number input and output in locales with a decimal comma / other group separators.
# Skipped (exit 77) where the locale is not installed (glibc-langpack-de/es/ru).
foreach(numi_locale de_DE es_ES ru_RU)
  add_test(NAME golden-${numi_locale} COMMAND numi-kde-tests locale ${numi_locale}.UTF-8)
  set_tests_properties(golden-${numi_locale} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
add_test(NAME engine-stress COMMAND numi-kde-tests stress)
add_test(NAME engine-process COMMAND numi-kde-tests engine)
add_test(NAME install-helper COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/shell/test-install-helper.sh)
set_tests_properties(qalc-math documentmodel editor-keyhandlers kwinrules kwinscript-dbus golden engine-stress engine-process
  PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# ── Packaging ────────────────────────────────────────────────────────────────
set(CPACK_PACKAGE_NAME "numi-kde")
set(CPACK_PACKAGE_VENDOR "DMYTRO SKORIN")
set(CPACK_PACKAGE_CONTACT "dev@skorin.online")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "KDE-native document calculator")
set(CPACK_PACKAGE_DESCRIPTION "numi-kde is a KDE-native document-style calculator with support for unit conversion, currency exchange, date arithmetic, and variables.")
set(CPACK_RPM_PACKAGE_DESCRIPTION "numi-kde is a KDE-native document-style calculator with support for unit conversion, currency exchange, date arithmetic, and variables.")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/DMYTROSKORIN/numi-kde")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/../LICENSE")
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${PROJECT_VERSION}-${CMAKE_SYSTEM_PROCESSOR}")

set(CPACK_GENERATOR "RPM")

set(CPACK_RPM_PACKAGE_LICENSE "Apache-2.0")
set(CPACK_RPM_PACKAGE_GROUP "Applications/Productivity")
set(CPACK_RPM_PACKAGE_REQUIRES "libqalculate, qt6-qtbase, qt6-qtbase-gui, qt6-qtdeclarative, kf6-kwindowsystem, kf6-kconfig, kf6-kdbusaddons, kf6-knotifications, kf6-qqc2-desktop-style, kf6-kdeclarative, polkit, dnf, curl")
if(KF6GlobalAccel_FOUND)
  string(APPEND CPACK_RPM_PACKAGE_REQUIRES ", kf6-kglobalaccel")
endif()

include(CPack)
