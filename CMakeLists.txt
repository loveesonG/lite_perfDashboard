cmake_minimum_required(VERSION 3.20)
project(lite_perfDashboard VERSION 0.5.0 LANGUAGES CXX)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(LITE_BUILD_MANAGER "Build the MySQL-backed server" ON)
include(CTest)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Protobuf REQUIRED)
pkg_check_modules(GRPC REQUIRED IMPORTED_TARGET grpc++)
find_program(GRPC_PLUGIN grpc_cpp_plugin REQUIRED)

add_library(lite_options INTERFACE)
target_compile_features(lite_options INTERFACE cxx_std_20)
target_include_directories(lite_options INTERFACE "${PROJECT_SOURCE_DIR}")
target_compile_options(lite_options INTERFACE
  $<$<COMPILE_LANG_AND_ID:CXX,GNU,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wsign-conversion;-Wshadow>)

set(gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(schema "${PROJECT_SOURCE_DIR}/proto/monitor.proto")
set(generated "${gen}/monitor.pb.cc" "${gen}/monitor.pb.h"
              "${gen}/monitor.grpc.pb.cc" "${gen}/monitor.grpc.pb.h")
add_custom_command(OUTPUT ${generated}
  COMMAND ${CMAKE_COMMAND} -E make_directory "${gen}"
  COMMAND protobuf::protoc -I "${PROJECT_SOURCE_DIR}/proto" -I "${Protobuf_INCLUDE_DIRS}"
          --cpp_out=${gen} --grpc_out=${gen} --plugin=protoc-gen-grpc=${GRPC_PLUGIN} "${schema}"
  DEPENDS "${schema}" protobuf::protoc "${GRPC_PLUGIN}" VERBATIM)
add_library(lite_proto STATIC ${generated})
target_include_directories(lite_proto SYSTEM PUBLIC "${gen}")
target_compile_features(lite_proto PRIVATE cxx_std_20)
target_link_libraries(lite_proto PUBLIC PkgConfig::GRPC protobuf::libprotobuf Threads::Threads)

add_library(lite_proc STATIC worker/procfs.cpp)
target_link_libraries(lite_proc PUBLIC lite_options)

add_library(lite_common STATIC common/config.cpp common/sample.cpp)
target_link_libraries(lite_common PUBLIC lite_options lite_proto)
add_library(lite_delivery STATIC worker/retry.cpp)
target_link_libraries(lite_delivery PUBLIC lite_common)
option(LITE_ENABLE_EBPF "Embed optional Linux raw tracepoint counters" OFF)
add_executable(lite_worker worker/main.cpp worker/optional.cpp)
target_link_libraries(lite_worker PRIVATE lite_delivery lite_proc ${CMAKE_DL_LIBS})
if(LITE_ENABLE_EBPF)
  pkg_check_modules(BPF REQUIRED IMPORTED_TARGET libbpf>=0.5)
  find_program(BPF_CLANG clang REQUIRED)
  find_program(XXD xxd REQUIRED)
  add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/events.inc"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/events.bpf.o"
    COMMAND "${BPF_CLANG}" -target bpf -O2 -g -Wall -Werror -I/usr/include/${CMAKE_LIBRARY_ARCHITECTURE}
            -c "${PROJECT_SOURCE_DIR}/worker/events.bpf.c" -o events.bpf.o
    COMMAND "${XXD}" -i events.bpf.o events.inc
    DEPENDS worker/events.bpf.c VERBATIM)
  target_sources(lite_worker PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/events.inc")
  target_include_directories(lite_worker PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_definitions(lite_worker PRIVATE LITE_ENABLE_EBPF=1)
  target_link_libraries(lite_worker PRIVATE PkgConfig::BPF)
endif()
add_executable(lite_query client/main.cpp)
target_link_libraries(lite_query PRIVATE lite_common)

if(LITE_BUILD_MANAGER)
  pkg_check_modules(MYSQL REQUIRED IMPORTED_TARGET mysqlclient)
  add_library(lite_backend STATIC manager/store.cpp manager/services.cpp)
  target_link_libraries(lite_backend PUBLIC lite_common PRIVATE PkgConfig::MYSQL)
  option(LITE_BUILD_BENCHMARK "Build isolated Push benchmark client" OFF)
  if(LITE_BUILD_BENCHMARK)
    target_compile_definitions(lite_backend PUBLIC LITE_POOL_METRICS=1)
    add_executable(push_bench tests/push_bench.cpp)
    target_link_libraries(push_bench PRIVATE lite_common)
  endif()
  add_executable(lite_manager manager/main.cpp)
  target_link_libraries(lite_manager PRIVATE lite_backend)
endif()

if(BUILD_TESTING)
  add_executable(rpc_probe tests/rpc_probe.cpp)
  target_link_libraries(rpc_probe PRIVATE lite_common)
  # Integration executables require an explicitly selected, isolated test Manager.
  add_executable(ack_loss_server tests/ack_loss_server.cpp)
  target_link_libraries(ack_loss_server PRIVATE lite_common)
  add_executable(replay_test tests/replay_test.cpp)
  target_link_libraries(replay_test PRIVATE lite_common)
  add_executable(retry_test tests/retry_test.cpp)
  target_link_libraries(retry_test PRIVATE lite_delivery)
  add_test(NAME retry COMMAND retry_test)
  add_executable(contract_test tests/contract_test.cpp)
  target_link_libraries(contract_test PRIVATE lite_common)
  add_test(NAME contract COMMAND contract_test)
  add_executable(collect_test tests/collect_test.cpp)
  target_link_libraries(collect_test PRIVATE lite_proc)
  add_test(NAME collectors COMMAND collect_test)
endif()
