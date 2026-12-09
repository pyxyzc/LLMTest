cmake_minimum_required(VERSION 3.14)
project(nids_kv_benchmark LANGUAGES CXX)

if(DEFINED ENV{ASCEND_HOME_PATH})
    set(ASCEND_HOME_PATH "$ENV{ASCEND_HOME_PATH}")
endif()
if(NOT ASCEND_HOME_PATH)
    message(FATAL_ERROR "Set ASCEND_HOME_PATH to the CANN toolkit directory or source the CANN environment.")
endif()

find_package(rdma CONFIG REQUIRED)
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
