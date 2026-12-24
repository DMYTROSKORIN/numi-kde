cmake_minimum_required(VERSION 3.24)

project(numi-kde-native VERSION 0.1.94 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# Packaged for /usr (the RPM, NUMI_KDE_LIBEXECDIR, /etc for SYSCONFDIR):
# default the prefix to it instead of /usr/local unless one is given.
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Install prefix" FORCE)
endif()
include(GNUInstallDirs)

# 6.8: qt_policy(QTP0004) below; KF6 6.0: KNotificationAction and friends.
find_package(Qt6 6.8 REQUIRED COMPONENTS Core DBus Gui Widgets Network Qml Quick QuickControls2 Concurrent Test)
find_package(PkgConfig REQUIRED)
pkg_check_modules(QALCULATE REQUIRED libqalculate)
# Per-framework packages: the KF6 umbrella config comes with ECM, which the
# project does not otherwise need.
find_package(KF6WindowSystem 6.0 REQUIRED)
find_package(KF6Config 6.0 REQUIRED)
find_package(KF6DBusAddons 6.0 REQUIRED)
find_package(KF6Notifications 6.0 REQUIRED)
find_package(KF6GlobalAccel 6.0 QUIET)

# Reverse-DNS application id: desktop file, AppStream id, icon name and
# Wayland app_id (via QGuiApplication::desktopFileName) all use it.
set(NUMI_KDE_APP_ID "online.skorin.numi-kde")

qt_policy(SET QTP0001 NEW)
qt_policy(SET QTP0004 NEW)

# ── Hardening (Fedora %optflags / %build_ldflags equivalent) ─────────────────
# The RPM is built by CPack, not rpmbuild, so Fedora's redhat-rpm-config flags
# are not injected: ask for them here. PIE + full RELRO + CET everywhere;
# FORTIFY only for optimised builds (glibc warns and ignores it at -O0).
option(NUMI_KDE_HARDENING "Build with Fedora hardening flags (PIE, RELRO, FORTIFY, CET)" ON)
if(NUMI_KDE_HARDENING AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  include(CheckPIESupported)
  check_pie_supported(LANGUAGES CXX)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  add_compile_options(
    -fstack-protector-strong
    -fstack-clash-protection
    -D_GLIBCXX_ASSERTIONS
    "$<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=3>"
  )
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i.86")
    add_compile_options(-fcf-protection=full)
  endif()
  add_link_options(-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack)
endif()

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
  src/historymodel.cpp
  src/historymodel.h
  src/unixsignalwatcher.cpp
  src/unixsignalwatcher.h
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
    qml/HistoryNotice.qml
)
# Bytecode only, no qmlcachegen C++ (AOT): the generated C++ links against
# QQmlPrivate::AOTCompiledContext, which pins the binary (and the RPM) to
# libQt6Qml.so.6(Qt_6.<minor>_PRIVATE_API) - every Qt minor update in Fedora
# would make the package uninstallable. Byte code is checked for the Qt
# version at load time and recompiled from the embedded source if needed.
set_target_properties(numi-kde PROPERTIES QT_QMLCACHEGEN_ARGUMENTS "--only-bytecode")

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
# `cmake --build <dir> --target semgrep-check` runs the project rules on demand.
# It is not part of the default build any more: a locally broken semgrep
# (semgrep-core SIGSEGV on a small stack) used to fail the whole build. CI and
# the pre-commit hook run semgrep separately. -DNUMI_KDE_SEMGREP=ON restores the
# old behaviour; even then a semgrep that cannot run only prints a warning.
option(NUMI_KDE_SEMGREP "Run semgrep as part of building numi-kde" OFF)
find_program(SEMGREP_BIN semgrep)
if(SEMGREP_BIN)
  # Project rules only: the online registry (--config auto) made the build
  # depend on network access and on rule sets that change under us.
  add_custom_target(semgrep-check
    COMMAND ${CMAKE_COMMAND} -E env SEMGREP_BIN=${SEMGREP_BIN}
            bash ${CMAKE_CURRENT_SOURCE_DIR}/../scripts/check-semgrep.sh
            kde/src kde/qml kde/tests kde/resources packaging scripts
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
    COMMENT "Running Semgrep static analysis..."
    VERBATIM
  )
  if(NUMI_KDE_SEMGREP)
    add_dependencies(numi-kde semgrep-check)
  endif()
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
  DESTINATION ${CMAKE_INSTALL_FULL_SYSCONFDIR}/pki/rpm-gpg
)
# KWin script: remembers window positions on Wayland (see resources/kwin-script/contents/code/main.js)
install(DIRECTORY resources/kwin-script/
  DESTINATION ${CMAKE_INSTALL_DATADIR}/kwin/scripts/numi-kde-window-memory
)
install(FILES ../NOTICE
  DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/numi-kde
)
# Marked %license in the RPM (CPACK_RPM_USER_FILELIST below).
install(FILES ../LICENSE
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/numi-kde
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
  tests/history_test.cpp
  src/documentmodel.cpp
  src/historymodel.cpp
  src/unixsignalwatcher.cpp
  src/engineclient.cpp
  src/engineprotocol.cpp
  src/qalcbridge.cpp
  src/syntaxhighlighter.cpp
  src/kwinrulemanager.cpp
  src/windowmemory.cpp
  src/shortcutmanager.cpp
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
add_test(NAME kde-integration COMMAND numi-kde-tests integration)
add_test(NAME golden COMMAND numi-kde-tests golden)
# Number input and output in locales with a decimal comma / other group separators.
# Skipped (exit 77) where the locale is not installed (glibc-langpack-de/es/ru).
foreach(numi_locale de_DE es_ES ru_RU)
  add_test(NAME golden-${numi_locale} COMMAND numi-kde-tests locale ${numi_locale}.UTF-8)
  set_tests_properties(golden-${numi_locale} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
add_test(NAME engine-stress COMMAND numi-kde-tests stress)
add_test(NAME engine-process COMMAND numi-kde-tests engine)
add_test(NAME history COMMAND numi-kde-tests history)
add_test(NAME install-helper COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/shell/test-install-helper.sh)
add_test(NAME semgrep-wrapper COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/shell/test-check-semgrep.sh)
add_test(NAME uninstall-purge COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/shell/test-uninstall-purge.sh)
set_tests_properties(qalc-math documentmodel editor-keyhandlers kwinrules kwinscript-dbus kde-integration golden engine-stress engine-process history
  PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

# qmllint must stay at 0 warnings (audit 2026-12-23 kde-compat #9): no context
# properties, required properties for delegate roles, no untyped Window.window.*.
# qmllint ships with qt6-qtdeclarative-devel; the test is skipped without it.
if(TARGET Qt6::qmllint)
  set(NUMI_KDE_QMLLINT "$<TARGET_FILE:Qt6::qmllint>")
else()
  find_program(NUMI_KDE_QMLLINT NAMES qmllint qmllint-qt6
    HINTS "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_BINS}" /usr/lib64/qt6/bin /usr/lib/qt6/bin)
endif()
if(NUMI_KDE_QMLLINT)
  file(GLOB NUMI_KDE_QML_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/qml/*.qml")
  add_test(NAME qmllint COMMAND ${NUMI_KDE_QMLLINT} --max-warnings 0 ${NUMI_KDE_QML_SOURCES})
else()
  message(STATUS "qmllint not found: the qmllint test is not registered")
endif()

# ── Packaging ────────────────────────────────────────────────────────────────
set(CPACK_PACKAGE_NAME "numi-kde")
set(CPACK_PACKAGE_VENDOR "DMYTRO SKORIN")
set(CPACK_PACKAGE_CONTACT "dev@skorin.online")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "KDE-native document calculator")
set(CPACK_PACKAGE_DESCRIPTION "numi-kde is a KDE-native document-style calculator with support for unit conversion, currency exchange, date arithmetic, and variables.")
# Wrapped at 80 columns (rpmlint description-line-too-long).
set(CPACK_RPM_PACKAGE_DESCRIPTION "numi-kde is a KDE-native document-style calculator with support for unit\nconversion, currency exchange, date arithmetic, and variables.")
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/DMYTROSKORIN/numi-kde")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_SOURCE_DIR}/../LICENSE")
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${PROJECT_VERSION}-${CMAKE_SYSTEM_PROCESSOR}")

set(CPACK_GENERATOR "RPM")
set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")

set(CPACK_RPM_PACKAGE_LICENSE "Apache-2.0")
# CPack always writes a Group: tag; "Unspecified" is what rpm itself uses.
set(CPACK_RPM_PACKAGE_GROUP "Unspecified")
set(CPACK_RPM_PACKAGE_URL "https://github.com/DMYTROSKORIN/numi-kde")
# Release "1%{?dist}" (1.fc44, 1.fc45...). The asset name stays
# numi-kde-X.Y.Z-x86_64.rpm (CPACK_PACKAGE_FILE_NAME) for install.sh and the
# update helper.
set(CPACK_RPM_PACKAGE_RELEASE 1)
set(CPACK_RPM_PACKAGE_RELEASE_DIST ON)
set(CPACK_PACKAGE_RELOCATABLE OFF)   # CPack defaults to a relocatable package (Prefix: /usr)
set(CPACK_RPM_PACKAGE_RELOCATABLE OFF)
set(CPACK_RPM_PACKAGE_AUTOREQPROV ON)
set(CPACK_STRIP_FILES ON)
set(CPACK_RPM_USER_FILELIST "%license ${CMAKE_INSTALL_FULL_DATADIR}/licenses/numi-kde/LICENSE")
# Directories owned by filesystem, hicolor-icon-theme, kwin, polkit,
# knotifications, fedora-gpg-keys...: the package must not claim them.
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
  /etc/pki
  /etc/pki/rpm-gpg
  /usr/libexec
  /usr/share/applications
  /usr/share/metainfo
  /usr/share/icons
  /usr/share/icons/hicolor
  /usr/share/kwin
  /usr/share/kwin/scripts
  /usr/share/knotifications6
  /usr/share/licenses
  /usr/share/polkit-1
  /usr/share/polkit-1/actions
)
file(GLOB _numi_icon_sizes RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/hicolor"
     "${CMAKE_CURRENT_SOURCE_DIR}/resources/icons/hicolor/*")
foreach(_size IN LISTS _numi_icon_sizes)
  list(APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
       /usr/share/icons/hicolor/${_size} /usr/share/icons/hicolor/${_size}/apps)
endforeach()
# CPack's built-in %changelog is dated 2010; rpm derives SOURCE_DATE_EPOCH from
# it and clamped every file's mtime to 4 Jul 2010. Date it to the build
# (or to $SOURCE_DATE_EPOCH when set, for reproducible builds).
string(TIMESTAMP _numi_rpm_date "%a %b %d %Y" UTC)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/rpm-changelog"
  "* ${_numi_rpm_date} DMYTRO SKORIN <dev@skorin.online> - ${PROJECT_VERSION}-1\n- Release ${PROJECT_VERSION}, see CHANGELOG.md\n")
set(CPACK_RPM_CHANGELOG_FILE "${CMAKE_CURRENT_BINARY_DIR}/rpm-changelog")
set(CPACK_RPM_PACKAGE_REQUIRES "libqalculate, qt6-qtbase, qt6-qtbase-gui, qt6-qtdeclarative, kf6-kwindowsystem, kf6-kconfig, kf6-kdbusaddons, kf6-knotifications, kf6-qqc2-desktop-style, kf6-kdeclarative, polkit, dnf, curl")
if(KF6GlobalAccel_FOUND)
  string(APPEND CPACK_RPM_PACKAGE_REQUIRES ", kf6-kglobalaccel")
endif()

include(CPack)
