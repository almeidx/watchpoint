cmake_minimum_required(VERSION 3.25)
# Release version (semver, may carry a -alpha.N/-beta.N/-rc.N suffix). Bumped by
# .github/scripts/bump-version.sh together with packaging/; project() only takes the numeric part.
set(WATCHPOINT_VERSION 1.0.4)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" WATCHPOINT_VERSION_NUMERIC "${WATCHPOINT_VERSION}")
project(watchpoint VERSION ${WATCHPOINT_VERSION_NUMERIC} DESCRIPTION "Task manager for Linux" LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # build/compile_commands.json, which clangd finds

include(GNUInstallDirs)
include(CheckIPOSupported)
check_ipo_supported(RESULT WATCHPOINT_IPO LANGUAGES CXX)

find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets DBus)
find_package(Threads REQUIRED)
qt_standard_project_setup()

add_compile_options(-Wall -Wextra -Wpedantic)

set(WATCHPOINT_HELPER_PATH "${CMAKE_INSTALL_FULL_LIBEXECDIR}/watchpoint/watchpoint-helper")

# Privileged helper (file capabilities): plain C++, no Qt, no exceptions, no heap.
add_executable(watchpoint-helper helper/main.cpp src/procfs.cpp src/procfs.h src/helperprotocol.h)
target_include_directories(watchpoint-helper PRIVATE src)
target_compile_options(watchpoint-helper PRIVATE -fno-exceptions -fno-rtti)
target_link_options(watchpoint-helper PRIVATE -Wl,--as-needed)

qt_add_executable(watchpoint
    src/apps.cpp src/apps.h
    src/collector.cpp src/collector.h
    src/gpu.cpp src/gpu.h
    src/graph.cpp src/graph.h
    src/headerroles.h
    src/headerview.cpp src/headerview.h
    src/helperclient.cpp src/helperclient.h
    src/helperprotocol.h
    src/history.h
    src/itemdelegate.cpp src/itemdelegate.h
    src/main.cpp
    src/mainwindow.cpp src/mainwindow.h
    src/paths.h
    src/performanceview.cpp src/performanceview.h
    src/processmodel.cpp src/processmodel.h
    src/processview.cpp src/processview.h
    src/procfs.cpp src/procfs.h
    src/sampler.cpp src/sampler.h
    src/search.h
    src/servicemodel.cpp src/servicemodel.h
    src/snapshot.h
    src/sysinfo.cpp src/sysinfo.h
    src/units.cpp src/units.h
)
target_link_libraries(watchpoint PRIVATE Qt6::Widgets Qt6::DBus Threads::Threads ${CMAKE_DL_LIBS})
target_link_options(watchpoint PRIVATE -Wl,--as-needed)
target_compile_definitions(watchpoint PRIVATE
    WATCHPOINT_VERSION="${WATCHPOINT_VERSION}"
    WATCHPOINT_HELPER_PATH="${WATCHPOINT_HELPER_PATH}"
    QT_NO_CAST_FROM_ASCII
    QT_NO_CAST_TO_ASCII
    QT_NO_URL_CAST_FROM_STRING
    QT_NO_KEYWORDS
    QT_NO_FOREACH
    QT_USE_QSTRINGBUILDER
)

if(WATCHPOINT_IPO)
    set_target_properties(watchpoint watchpoint-helper PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
endif()

option(WATCHPOINT_TESTS "Build the tests" OFF)
if(WATCHPOINT_TESTS)
    enable_testing()
    add_executable(grouping-test tests/grouping.cpp src/apps.cpp src/collector.cpp src/gpu.cpp src/helperclient.cpp src/procfs.cpp)
    target_include_directories(grouping-test PRIVATE src)
    target_compile_definitions(grouping-test PRIVATE WATCHPOINT_HELPER_PATH="") # not an installed helper
    target_compile_options(grouping-test PRIVATE -Wno-missing-field-initializers) # designated initializers leave out the defaults
    target_link_libraries(grouping-test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME grouping COMMAND grouping-test)
endif()

install(TARGETS watchpoint RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS watchpoint-helper RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/watchpoint)
install(FILES data/watchpoint.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(DIRECTORY data/icons/hicolor/ DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor)

# The Debian package: cpack -G DEB in a build configured with -DCMAKE_INSTALL_PREFIX=/usr. The Arch and RPM packages
# are packaging/PKGBUILD and packaging/watchpoint.spec.
set(CPACK_PACKAGE_CONTACT "almeidx <github@almeidx.dev>")
# '~' sorts a prerelease before its release, as in the RPM.
string(REPLACE "-" "~" CPACK_DEBIAN_PACKAGE_VERSION "${WATCHPOINT_VERSION}")
set(CPACK_DEBIAN_PACKAGE_RELEASE 1)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/almeidx/watchpoint")
set(CPACK_DEBIAN_PACKAGE_SECTION utils)
# dpkg-shlibdeps adds the libraries. libcap2-bin is for packaging/deb/postinst.
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libcap2-bin, hicolor-icon-theme")
# pkexec, to end processes owned by other users; authentication to start and stop services.
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "pkexec, polkitd")
set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA "${CMAKE_CURRENT_SOURCE_DIR}/packaging/deb/postinst")
include(CPack)
