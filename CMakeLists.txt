cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{PU_COMMIT_VERSION})
    set(PROJECT_VER "$ENV{PU_COMMIT_VERSION}")
else()
    set(PROJECT_VER "0.1.0")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(pepeunit_zigbee_station)
