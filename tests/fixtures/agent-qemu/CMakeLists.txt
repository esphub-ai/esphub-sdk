cmake_minimum_required(VERSION 3.16)
set(COMPONENTS main)
set(PROJECT_VER "qemu-probe")
# The repository root is the component. Check it out as a directory named eh_agent.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../..")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(agent-qemu)
