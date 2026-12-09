cmake_minimum_required(VERSION 3.14)
project(nids_kv_benchmark LANGUAGES CXX)

if(DEFINED ENV{ASCEND_HOME_PATH})
    set(ASCEND_HOME_PATH "$ENV{ASCEND_HOME_PATH}")
endif()
if(NOT ASCEND_HOME_PATH)
    message(FATAL_ERROR "Set ASCEND_HOME_PATH to the CANN toolkit directory or source the CANN environment.")
endif()

# The SDK writes rdma-config.cmake to its build tree, but exports its targets on install.
if(NOT EXISTS "${rdma_DIR}/rdma-config.cmake" OR NOT EXISTS "${rdma_DIR}/rdma-targets.cmake")
    unset(_rdma_package_dir CACHE)
    find_path(_rdma_package_dir NAMES rdma-targets.cmake
        HINTS "${rdma_DIR}" "${rdma_ROOT}" ENV rdma_DIR ENV rdma_ROOT
        PATH_SUFFIXES lib/cmake/rdma lib64/cmake/rdma "lib/${CMAKE_LIBRARY_ARCHITECTURE}/cmake/rdma"
                      install/lib/cmake/rdma install/lib64/cmake/rdma)
    if(NOT _rdma_package_dir OR NOT EXISTS "${_rdma_package_dir}/rdma-config.cmake")
        message(FATAL_ERROR
            "Installed NIDS SDK package not found (rdma_DIR='${rdma_DIR}').\n"
            "Install the SDK with nids_aiv_roce/scripts/build.sh --install, then set rdma_DIR to "
            "<install-prefix>/lib/cmake/rdma or <install-prefix>/lib64/cmake/rdma. "
            "That directory must contain rdma-config.cmake and rdma-targets.cmake.")
    endif()
    set(rdma_DIR "${_rdma_package_dir}" CACHE PATH "Installed NIDS SDK CMake package directory" FORCE)
    unset(_rdma_package_dir CACHE)
endif()
find_package(rdma CONFIG REQUIRED)
message(STATUS "NIDS SDK package: ${rdma_DIR}")
if(NOT TARGET rdma::ascend_runtime)
    message(FATAL_ERROR "The NIDS SDK could not import Ascend runtime. Check ASCEND_HOME_PATH/lib64/libruntime.so.")
endif()

find_path(ASCEND_ACL_INCLUDE_DIR NAMES acl/acl.h
    PATHS "${ASCEND_HOME_PATH}/include" "${ASCEND_HOME_PATH}/${CMAKE_SYSTEM_PROCESSOR}-linux/include"
    NO_DEFAULT_PATH)
find_library(ASCENDCL_LIBRARY NAMES ascendcl
    PATHS "${ASCEND_HOME_PATH}/lib64" NO_DEFAULT_PATH)
if(NOT ASCEND_ACL_INCLUDE_DIR OR NOT ASCENDCL_LIBRARY)
    message(FATAL_ERROR "Ascend ACL headers or libascendcl are missing from ${ASCEND_HOME_PATH}.")
endif()
find_package(Threads REQUIRED)

add_executable(nids_kv_benchmark
    src/nids_kv_benchmark.cpp
    src/benchmark_devices.cpp
    src/benchmark_report.cpp
)
target_compile_features(nids_kv_benchmark PRIVATE cxx_std_17)
target_include_directories(nids_kv_benchmark PRIVATE
    "${ASCEND_ACL_INCLUDE_DIR}"
    "${ASCEND_HOME_PATH}/include"
    "${ASCEND_HOME_PATH}/include/aclnn"
    "${ASCEND_HOME_PATH}/${CMAKE_SYSTEM_PROCESSOR}-linux/include"
)
target_link_libraries(nids_kv_benchmark PRIVATE
    rdma::rdma
    rdma::ascend_runtime
    "${ASCENDCL_LIBRARY}"
    Threads::Threads
    ${CMAKE_DL_LIBS}
)
