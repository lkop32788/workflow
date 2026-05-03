cmake_minimum_required(VERSION 3.10)

set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "build type")

project(mgmt-system
    LANGUAGES C CXX
)

# ─── Find the Workflow library ────────────────────────────────────────────────
# Run `cmake -B build -S . -DCMAKE_PREFIX_PATH=/path/to/workflow/_lib/cmake`
# if the workflow install is in a non-standard location.
find_package(workflow REQUIRED CONFIG HINTS ..)
include_directories(
    ${WORKFLOW_INCLUDE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}   # allows #include "common/Protocol.h" etc.
)
link_directories(${WORKFLOW_LIB_DIR})

find_library(WORKFLOW_LIB NAMES libworkflow.a workflow HINTS ${WORKFLOW_LIB_DIR})
find_package(OpenSSL REQUIRED)
find_library(LIBRT rt)

# ─── Compiler flags ───────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS}   -Wall -fPIC -pipe")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -fPIC -pipe")

# ─── Shared link libraries ────────────────────────────────────────────────────
if (APPLE)
    set(COMMON_LIBS ${WORKFLOW_LIB} pthread OpenSSL::SSL OpenSSL::Crypto)
elseif (ANDROID)
    set(COMMON_LIBS ${WORKFLOW_LIB} ssl crypto c)
else ()
    set(COMMON_LIBS ${WORKFLOW_LIB} pthread OpenSSL::SSL OpenSSL::Crypto ${LIBRT})
endif ()

# ─── Common message library ───────────────────────────────────────────────────
add_library(ra_message STATIC
    common/RAMessage.cc
)

# ─── Server ───────────────────────────────────────────────────────────────────
add_executable(ra-server
    server/main.cc
    server/ClientManager.cc
    server/SessionManager.cc
)
target_link_libraries(ra-server ra_message ${COMMON_LIBS})
set_target_properties(ra-server PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

# ─── Client agent ─────────────────────────────────────────────────────────────
add_executable(ra-client
    client/main.cc
    client/Connection.cc
)
target_link_libraries(ra-client ra_message ${COMMON_LIBS})
set_target_properties(ra-client PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
