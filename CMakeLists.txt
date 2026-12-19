cmake_minimum_required(VERSION 3.20)

project(dng
    VERSION 1.7.1
    DESCRIPTION "Adobe DNG SDK"
    LANGUAGES CXX C
)

set(CMAKE_CXX_STANDARD 11)

# libjxl has no CMake package: cmake/FindJXL.cmake finds it, and makes targets
# of it. The dng target links those by name, so the installed package carries
# no path of the machine it was built on; whoever uses the package finds
# libjxl again with the same module (Config.cmake.in).
#
# For static builds libjxl requires -DJXL_STATIC_DEFINE
# This assumes that if BUILD_SHARED_LIBS is not set (making this library static)
# then JXL was also built as a static library, whose own dependencies
# (Brotli, Highway, Little CMS) must then be linked as well.
if (BUILD_SHARED_LIBS)
    set(DNG_JXL_STATIC OFF)
else()
    message("Using static libjxl")
    set(DNG_JXL_STATIC ON)
endif()
set(JXL_STATIC ${DNG_JXL_STATIC})
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
find_package(JXL REQUIRED)

find_package(ZLIB REQUIRED)

if (NOT TARGET XMP::XMPCore)
    find_package(XMP CONFIG REQUIRED)
endif()

message("XMP INCLUDE DIR: ${XMP_INCLUDE_DIR}")
get_property(XMP_LIB TARGET XMP::XMPCore PROPERTY LOCATION)
get_property(XMP_FILES_LIB TARGET XMP::XMPFiles PROPERTY LOCATION)

message("XMP CORE Library: ${XMP_LIB}")
message("XMP Files Library: ${XMP_FILES_LIB}")

file(GLOB DNG_SOURCES src/*.cpp)

add_library(dng ${DNG_SOURCES})
target_include_directories(dng PRIVATE ${XMP_INCLUDE_DIR})
target_link_libraries(dng PUBLIC
    ZLIB::ZLIB XMP::XMPFiles XMP::XMPCore
    JXL::jxl JXL::jxl_threads JXL::jxl_cms)
target_compile_definitions(dng PUBLIC "-DJXL_STATIC_DEFINE=1")

set(DNG_DEFINITIONS
    -DqDNGUseXMP=1
    -DqDNGXMPFiles=1
    -DqDNGXMPDocOps=0
)

if (APPLE)
    if (CMAKE_SYSTEM_NAME MATCHES "iOS")
        list(APPEND DNG_DEFINITIONS
            -DIOS_ENV=1
            -DqiPhone=1
        )
    else()
        list(APPEND DNG_DEFINITIONS
            -DMAC_ENV=1
            -DqMacOS=1
        )
    endif()
elseif (ANDROID)
    list(APPEND DNG_DEFINITIONS
        -DANDROID_ENV=1
        -DqAndroid=1
    )
elseif (WIN32)
    list(APPEND DNG_DEFINITIONS
        -DWIN_ENV=1
        -DqWinOS=1
    )
else()
    list(APPEND DNG_DEFINITIONS
        -DUNIX_ENV=1
        -DqLinux=1
    )
endif()

if (CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "arm64")
    list(APPEND DNG_DEFINITIONS -DqDNGBigEndian=0)
endif()

target_compile_definitions(dng PUBLIC ${DNG_DEFINITIONS})

set(DNG_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(dng PUBLIC
    $<BUILD_INTERFACE:${DNG_INCLUDE_DIRS}>
    $<INSTALL_INTERFACE:include/dng>)

# Install targets
file(GLOB DNG_HEADERS src/*.h)
include(GNUInstallDirs)
install(TARGETS dng EXPORT DngTargets)
install(FILES ${DNG_HEADERS} DESTINATION include/dng)
install(EXPORT DngTargets FILE DNGTargets.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DNG)

set(DNG_INSTALL_INCLUDE_DIR include/dng)

include(CMakePackageConfigHelpers)
# Configure the package
configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/Config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/DNGConfig.cmake
    PATH_VARS DNG_INSTALL_INCLUDE_DIR
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DNG
)

# Generate version file
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/DNGConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

# Install the config files
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/DNGConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/DNGConfigVersion.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/FindJXL.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DNG
)

