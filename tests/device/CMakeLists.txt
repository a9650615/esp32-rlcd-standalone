# The real firmware, built with test hooks. NOT a release build and never
# packaged as one: see README.md.
#
# The product sources are compiled unmodified from ../../. The hooks replace a
# few driver calls at link time (-Wl,--wrap) and live only in this directory,
# which the release project never looks at.
cmake_minimum_required(VERSION 3.16)

set(repo "${CMAKE_CURRENT_LIST_DIR}/../..")
if(NOT DEFINED RLCD_TARGET)
    set(RLCD_TARGET qemu)
endif()
if(NOT RLCD_TARGET MATCHES "^(qemu|board)$")
    message(FATAL_ERROR "RLCD_TARGET must be qemu or board")
endif()

set(EXTRA_COMPONENT_DIRS "${repo}/components" "${repo}/modules" "${repo}/main")
set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
set(SDKCONFIG_DEFAULTS
    "${repo}/sdkconfig.defaults;${CMAKE_CURRENT_LIST_DIR}/sdkconfig.${RLCD_TARGET}")
if(RLCD_EXTRA_DEFAULTS)
    list(APPEND SDKCONFIG_DEFAULTS "${RLCD_EXTRA_DEFAULTS}")
endif()

# Override with -DPROJECT_VER=X.Y.Z to make an update for the running image.
if(NOT DEFINED PROJECT_VER)
    file(STRINGS "${repo}/version.txt" PROJECT_VER LIMIT_COUNT 1)
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(layout_carousel)
