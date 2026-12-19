# Finds libjxl, which installs pkg-config files but no CMake package.
#
# Defines the imported targets JXL::jxl, JXL::jxl_threads and JXL::jxl_cms.
# Set JXL_STATIC to say that libjxl is a static library: its own dependencies
# (Brotli, Highway and Little CMS) are then found too, and linked after it.
#
# This file is installed with the DNG package, which uses it to find libjxl
# again wherever the package ends up: nothing found here is written into the
# package's exported targets, so an installed DNG can be moved or copied.

include(FindPackageHandleStandardArgs)

find_path(JXL_INCLUDE_DIR jxl/decode.h)
find_library(JXL_LIBRARY NAMES jxl)
find_library(JXL_THREADS_LIBRARY NAMES jxl_threads)
find_library(JXL_CMS_LIBRARY NAMES jxl_cms)

set(_jxl_required JXL_LIBRARY JXL_THREADS_LIBRARY JXL_CMS_LIBRARY JXL_INCLUDE_DIR)

if (JXL_STATIC)
    find_library(JXL_HWY_LIBRARY           NAMES hwy)
    find_library(JXL_BROTLI_COMMON_LIBRARY NAMES brotlicommon brotlicommon-static)
    find_library(JXL_BROTLI_DEC_LIBRARY    NAMES brotlidec brotlidec-static)
    find_library(JXL_BROTLI_ENC_LIBRARY    NAMES brotlienc brotlienc-static)
    find_library(JXL_LCMS2_LIBRARY         NAMES lcms2)
    list(APPEND _jxl_required
        JXL_HWY_LIBRARY JXL_BROTLI_COMMON_LIBRARY JXL_BROTLI_DEC_LIBRARY
        JXL_BROTLI_ENC_LIBRARY JXL_LCMS2_LIBRARY)
endif()

find_package_handle_standard_args(JXL REQUIRED_VARS ${_jxl_required})
unset(_jxl_required)

mark_as_advanced(
    JXL_INCLUDE_DIR JXL_LIBRARY JXL_THREADS_LIBRARY JXL_CMS_LIBRARY
    JXL_HWY_LIBRARY JXL_BROTLI_COMMON_LIBRARY JXL_BROTLI_DEC_LIBRARY
    JXL_BROTLI_ENC_LIBRARY JXL_LCMS2_LIBRARY)

if (JXL_FOUND AND NOT TARGET JXL::jxl)
    # What each library needs is what its pkg-config file requires. Static
    # libraries are linked in the order given, a library before those it uses.
    add_library(JXL::jxl_cms UNKNOWN IMPORTED)
    set_target_properties(JXL::jxl_cms PROPERTIES
        IMPORTED_LOCATION "${JXL_CMS_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${JXL_INCLUDE_DIR}")

    add_library(JXL::jxl_threads UNKNOWN IMPORTED)
    set_target_properties(JXL::jxl_threads PROPERTIES
        IMPORTED_LOCATION "${JXL_THREADS_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${JXL_INCLUDE_DIR}")

    add_library(JXL::jxl UNKNOWN IMPORTED)
    set_target_properties(JXL::jxl PROPERTIES
        IMPORTED_LOCATION "${JXL_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${JXL_INCLUDE_DIR}")
    target_link_libraries(JXL::jxl INTERFACE JXL::jxl_cms)

    if (JXL_STATIC)
        target_link_libraries(JXL::jxl_cms INTERFACE
            "${JXL_LCMS2_LIBRARY}" "${JXL_HWY_LIBRARY}")
        target_link_libraries(JXL::jxl INTERFACE
            "${JXL_BROTLI_DEC_LIBRARY}" "${JXL_BROTLI_ENC_LIBRARY}"
            "${JXL_BROTLI_COMMON_LIBRARY}" "${JXL_HWY_LIBRARY}")
    endif()
endif()
