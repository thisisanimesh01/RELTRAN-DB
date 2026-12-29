cmake_minimum_required(VERSION 3.22)

project(RelTranDB
  VERSION 0.1.1
  DESCRIPTION "Relational Transactional Database Engine in Modern C++20"
  LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)
find_package(OpenSSL REQUIRED)

option(RELTRAN_BUILD_TESTS "Build RelTran-DB unit and integration tests" ON)
option(RELTRAN_BUILD_BENCHMARKS "Build RelTran-DB microbenchmarks" ON)
option(RELTRAN_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(RELTRAN_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(RELTRAN_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(RELTRAN_ENABLE_COVERAGE "Enable GCC gcov coverage instrumentation" OFF)

add_library(reltran_compile_options INTERFACE)
target_compile_features(reltran_compile_options INTERFACE cxx_std_20)

if(MSVC)
  target_compile_options(reltran_compile_options INTERFACE /W4 /WX)
else()
  target_compile_options(reltran_compile_options INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Werror
  )
endif()

if(RELTRAN_ENABLE_ASAN)
  target_compile_options(reltran_compile_options INTERFACE -fsanitize=address -fno-omit-frame-pointer)
  target_link_options(reltran_compile_options INTERFACE -fsanitize=address)
endif()

if(RELTRAN_ENABLE_UBSAN)
  target_compile_options(reltran_compile_options INTERFACE -fsanitize=undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(reltran_compile_options INTERFACE -fsanitize=undefined -fno-sanitize-recover=all)
endif()

if(RELTRAN_ENABLE_TSAN)
  target_compile_options(reltran_compile_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(reltran_compile_options INTERFACE -fsanitize=thread)
endif()

if(RELTRAN_ENABLE_COVERAGE)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "RELTRAN_ENABLE_COVERAGE requires GCC.")
  endif()

  target_compile_options(reltran_compile_options INTERFACE --coverage -fprofile-update=atomic)
  target_link_options(reltran_compile_options INTERFACE --coverage)
endif()

add_library(reltran_core STATIC
  src/auth.cpp
  src/backup.cpp
  src/btree_index.cpp
  src/buffer_pool.cpp
  src/catalog.cpp
  src/checksum.cpp
  src/config.cpp
  src/database.cpp
  src/db_server.cpp
  src/disk_manager.cpp
  src/error.cpp
  src/file_io.cpp
  src/heap_table.cpp
  src/lock_manager.cpp
  src/logger.cpp
  src/lru_k_replacer.cpp
  src/net_socket.cpp
  src/page.cpp
  src/page_manager.cpp
  src/query_executor.cpp
  src/query_operators_ext.cpp
  src/query_planner.cpp
  src/recovery_manager.cpp
  src/schema.cpp
  src/serialization.cpp
  src/slotted_page.cpp
  src/sql_binder.cpp
  src/sql_lexer.cpp
  src/sql_parser.cpp
  src/sql_types.cpp
  src/storage_engine.cpp
  src/tcp_server.cpp
  src/transaction_manager.cpp
  src/version.cpp
  src/version_store.cpp
  src/wal.cpp
  src/wire_protocol.cpp
)

target_include_directories(reltran_core
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(reltran_core
  PUBLIC
    reltran_compile_options
    OpenSSL::Crypto
)

add_executable(reltran_cli
  src/main.cpp
)

set_target_properties(reltran_cli PROPERTIES OUTPUT_NAME reltran)

target_link_libraries(reltran_cli
  PRIVATE
    reltran_core
)

add_executable(reltran_server
  src/server_main.cpp
)

target_link_libraries(reltran_server
  PRIVATE
    reltran_core
)

add_library(reltran_client_sdk STATIC
  src/client_sdk.cpp
)

target_link_libraries(reltran_client_sdk
  PUBLIC
    reltran_core
)

add_executable(reltran_client
  src/client_main.cpp
)

target_link_libraries(reltran_client
  PRIVATE
    reltran_client_sdk
)

add_executable(reltran_sdk_example
  examples/client_sdk_example.cpp
)

target_link_libraries(reltran_sdk_example
  PRIVATE
    reltran_client_sdk
)

if(RELTRAN_BUILD_BENCHMARKS)
  add_executable(reltran_bench
    benchmarks/storage_bench.cpp
  )
  target_link_libraries(reltran_bench
    PRIVATE
      reltran_core
  )

  add_executable(reltran_concurrency_bench
    benchmarks/concurrency_bench.cpp
  )
  target_link_libraries(reltran_concurrency_bench
    PRIVATE
      reltran_core
  )

  add_executable(reltran_durability_bench
    benchmarks/durability_bench.cpp
  )
  target_link_libraries(reltran_durability_bench
    PRIVATE
      reltran_core
  )

  add_executable(reltran_server_bench
    benchmarks/server_bench.cpp
  )
  target_link_libraries(reltran_server_bench
    PRIVATE
      reltran_core
      reltran_client_sdk
  )

  add_executable(reltran_profile_bench
    benchmarks/profile_bench.cpp
  )
  target_link_libraries(reltran_profile_bench
    PRIVATE
      reltran_core
      reltran_client_sdk
  )

  find_package(SQLite3 QUIET)
  add_executable(reltran_comparative_bench
    benchmarks/comparative_bench.cpp
  )
  target_link_libraries(reltran_comparative_bench
    PRIVATE
      reltran_core
  )
  if(SQLite3_FOUND)
    target_compile_definitions(reltran_comparative_bench PRIVATE RELTRAN_HAS_SQLITE3=1)
    target_link_libraries(reltran_comparative_bench PRIVATE SQLite::SQLite3)
  endif()
endif()

if(RELTRAN_BUILD_TESTS)
  enable_testing()
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  )
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
  include(GoogleTest)

  add_executable(reltran_tests
    tests/acid_validation_test.cpp
    tests/auth_test.cpp
    tests/backup_restore_test.cpp
    tests/btree_index_test.cpp
    tests/buffer_pool_test.cpp
    tests/checkpoint_test.cpp
    tests/client_sdk_test.cpp
    tests/concurrent_execution_test.cpp
    tests/core_types_test.cpp
    tests/crash_recovery_test.cpp
    tests/db_server_test.cpp
    tests/deadlock_rollback_test.cpp
    tests/disk_manager_test.cpp
    tests/durable_commit_test.cpp
    tests/fault_injection_test.cpp
    tests/fuzz_targets_test.cpp
    tests/heap_catalog_test.cpp
    tests/lock_manager_test.cpp
    tests/mvcc_versions_test.cpp
    tests/observability_soak_test.cpp
    tests/page_manager_test.cpp
    tests/prepared_statement_test.cpp
    tests/query_executor_test.cpp
    tests/serialization_io_test.cpp
    tests/slotted_page_test.cpp
    tests/snapshot_isolation_test.cpp
    tests/sql_binder_test.cpp
    tests/sql_ddl_dml_test.cpp
    tests/sql_differential_test.cpp
    tests/sql_joins_agg_test.cpp
    tests/sql_optimizer_test.cpp
    tests/sql_parser_test.cpp
    tests/storage_integration_test.cpp
    tests/tcp_server_test.cpp
    tests/txn_lifecycle_test.cpp
    tests/version_reclamation_test.cpp
    tests/version_test.cpp
    tests/wal_test.cpp
    tests/wire_protocol_test.cpp
  )

  target_link_libraries(reltran_tests
    PRIVATE
      reltran_core
      reltran_client_sdk
      GTest::gtest_main
  )

  gtest_discover_tests(reltran_tests
    DISCOVERY_TIMEOUT 30
  )
endif()

install(TARGETS reltran_cli reltran_server reltran_client
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS reltran_core reltran_client_sdk
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/reltran
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)
