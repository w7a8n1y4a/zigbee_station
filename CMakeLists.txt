cmake_minimum_required(VERSION 3.16)

set(PEPEUNIT_CLIENT_DIR "" CACHE PATH "Directory containing the Pepeunit ESP-IDF client")
if(NOT EXISTS "${PEPEUNIT_CLIENT_DIR}/include/pu_client.h")
    message(FATAL_ERROR "Set PEPEUNIT_CLIENT_DIR to the Pepeunit ESP-IDF client source")
endif()
list(APPEND EXTRA_COMPONENT_DIRS "${PEPEUNIT_CLIENT_DIR}")

if(DEFINED ENV{PU_COMMIT_VERSION})
    set(PROJECT_VER "$ENV{PU_COMMIT_VERSION}")
else()
    set(PROJECT_VER "0.1.0")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(pepeunit_zigbee_station)
