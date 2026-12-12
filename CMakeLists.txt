# macOS build of foo_ultimate_playcount (foobar2000 v2 for macOS).
# The Windows build is still done with foo_ultimate_playcount.vcxproj (scripts/build.ps1); this file is macOS-only.
cmake_minimum_required(VERSION 3.20)

# One version number for both platforms: src/version.h.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/src/version.h" UPC_VERSION_LINE REGEX "UPC_VERSION_STRING")
string(REGEX MATCH "\"([0-9]+\\.[0-9]+\\.[0-9]+)\"" UPC_VERSION_MATCH "${UPC_VERSION_LINE}")
if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR "Could not read UPC_VERSION_STRING from src/version.h")
endif()

project(foo_ultimate_playcount VERSION ${CMAKE_MATCH_1} LANGUAGES C CXX OBJCXX)

if(NOT APPLE)
    message(FATAL_ERROR "This CMakeLists.txt builds the macOS component only. Use foo_ultimate_playcount.vcxproj on Windows.")
endif()

set(FOOBAR2000_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/sdk" CACHE PATH "Folder containing pfc/, foobar2000/ and libPPUI/ (the SDK in sdk/ by default)")
set(FOOBAR2000_SDK_LIBRARIES "" CACHE STRING "Semicolon-separated SDK static libraries (SDK, component_client, shared, pfc, helpers)")

if(NOT EXISTS "${FOOBAR2000_SDK_ROOT}/foobar2000/SDK/foobar2000.h")
    message(FATAL_ERROR "FOOBAR2000_SDK_ROOT does not hold the foobar2000 SDK: ${FOOBAR2000_SDK_ROOT}")
endif()
if(NOT FOOBAR2000_SDK_LIBRARIES)
    message(FATAL_ERROR "Set FOOBAR2000_SDK_LIBRARIES (scripts/build-mac.sh does this for you).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Minimum macOS version")

# SQLite, as on Windows (third_party/sqlite).
add_library(upc_sqlite OBJECT third_party/sqlite/sqlite3.c)
target_compile_definitions(upc_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION=1)
target_compile_options(upc_sqlite PRIVATE -w)
set_target_properties(upc_sqlite PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The part that doesn't need foobar2000 (also built as the unit tests, like tests/core_tests.vcxproj).
set(UPC_CORE_SOURCES
    src/store.cpp
    src/import_core.cpp
    src/lastfm_core.cpp
    src/listenbrainz_core.cpp
    src/maintenance.cpp
)

add_library(foo_ultimate_playcount MODULE
    ${UPC_CORE_SOURCES}
    src/cleanup.cpp
    src/config.cpp
    src/lastfm.cpp
    src/listenbrainz.cpp
    src/main.cpp
    mac/cleanup_dialog.mm
    mac/dialogs.mm
    mac/preferences_page.mm
    $<TARGET_OBJECTS:upc_sqlite>
)

target_compile_definitions(foo_ultimate_playcount PRIVATE NDEBUG=1)
target_include_directories(foo_ultimate_playcount PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${FOOBAR2000_SDK_ROOT}"
    "${FOOBAR2000_SDK_ROOT}/foobar2000"
)
set_source_files_properties(mac/cleanup_dialog.mm mac/dialogs.mm mac/preferences_page.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")

find_library(COCOA_FRAMEWORK Cocoa REQUIRED)
target_link_libraries(foo_ultimate_playcount PRIVATE ${FOOBAR2000_SDK_LIBRARIES} "${COCOA_FRAMEWORK}")

set_target_properties(foo_ultimate_playcount PROPERTIES
    PREFIX ""
    SUFFIX ""
    OUTPUT_NAME "foo_ultimate_playcount"
    BUNDLE TRUE
    BUNDLE_EXTENSION component
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_NAME "foo_ultimate_playcount"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.r1vage.foo-ultimate-playcount"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Info.plist.in"
)

# foobar2000 refuses unsigned code on Apple Silicon; ad-hoc sign the bundle.
add_custom_command(TARGET foo_ultimate_playcount POST_BUILD
    COMMAND codesign --force --sign - "$<TARGET_BUNDLE_DIR:foo_ultimate_playcount>"
    VERBATIM
)

# Unit tests of the core: build/core_tests, run by scripts/build-mac.sh.
add_executable(core_tests tests/core_tests.cpp ${UPC_CORE_SOURCES} $<TARGET_OBJECTS:upc_sqlite>)
