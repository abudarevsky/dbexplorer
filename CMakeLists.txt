cmake_minimum_required(VERSION 3.20)

project(dbexplorer
  VERSION 0.1.0
  DESCRIPTION "Terminal database browser for SQLite"
  LANGUAGES CXX)

# Provides the BUILD_TESTING option that gates the test targets below.
include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# --- Options ---------------------------------------------------------------
# The UI is optional so the storage/schema core can be configured, built and
# tested on a machine that has no FTXUI installed.
option(DBEXPLORER_BUILD_UI "Build the terminal user interface and the dbexplorer executable" ON)
option(DBEXPLORER_BUILD_TESTS "Build the unit tests" ON)
option(DBEXPLORER_SANITIZERS "Compile with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
mark_as_advanced(DBEXPLORER_BUILD_UI DBEXPLORER_BUILD_TESTS DBEXPLORER_SANITIZERS)

# --- Dependencies ---------------------------------------------------------
# All of them are target-scoped rather than global, so a consumer of the core
# library does not inherit this project's flags.
find_package(SQLite3 REQUIRED)          # provides SQLite::SQLite3
find_package(nlohmann_json REQUIRED)    # provides nlohmann_json::nlohmann_json

if(DBEXPLORER_BUILD_UI)
  # The UI uses ftxui::component (Screen/Dom/Element). It was developed and
  # verified against ftxui 7.0.3; see docs/dependencies.md for the provenance of
  # every dependency and its licence.
  find_package(ftxui REQUIRED)          # provides ftxui::ftxui
  if(DEFINED ftxui_VERSION)
    message(STATUS "Found ftxui ${ftxui_VERSION}")
  else()
    message(STATUS "Found ftxui (version not reported by its package)")
  endif()
endif()

# Catch2 is vendored as an amalgamation in third_party/catch2 so the project
# builds without a system package; see third_party/catch2/README.md.
set(CATCH2_AMALGAMATED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/catch2)

# Warnings and sanitizers are applied per target below.
set(DBEXPLORER_WARNINGS "")
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  set(DBEXPLORER_WARNINGS -Wall -Wextra -Wpedantic)
endif()
set(DBEXPLORER_SANITIZER_FLAGS "")
if(DBEXPLORER_SANITIZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    message(FATAL_ERROR "DBEXPLORER_SANITIZERS needs Clang or GCC")
  endif()
  set(DBEXPLORER_SANITIZER_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer
      -fno-sanitize-recover=all)
endif()

# --- Core library (no UI dependency) --------------------------------------
add_library(dbexplorer_core STATIC
  src/database/database.cpp
  src/database/database_error.cpp
  src/database/result_set.cpp
  src/database/row_cursor.cpp
  src/database/script_scanner.cpp
  src/database/sql_value.cpp
  src/database/sqlite_database.cpp
  src/database/transaction.cpp
  src/services/data_editor.cpp
  src/services/database_service.cpp
  src/services/export_service.cpp
  src/services/query_history.cpp
  src/services/query_service.cpp
  src/services/schema_service.cpp
  src/services/schema_cache.cpp
  src/services/sql_statements.cpp
  src/services/table_data_service.cpp
  src/services/csv_record.cpp
  src/services/export_options.cpp
  src/services/text_buffer.cpp
)

target_include_directories(dbexplorer_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(dbexplorer_core PUBLIC SQLite::SQLite3 nlohmann_json::nlohmann_json)
target_compile_features(dbexplorer_core PUBLIC cxx_std_20)
target_compile_options(dbexplorer_core PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})
if(DBEXPLORER_SANITIZERS)
  target_link_options(dbexplorer_core PUBLIC ${DBEXPLORER_SANITIZER_FLAGS})
endif()

# --- Application ------------------------------------------------------------
# The UI is a library of its own so the keyboard routing can be tested without a
# terminal: the tests drive the same dispatch the screen loop uses.
if(DBEXPLORER_BUILD_UI)
  add_library(dbexplorer_ui
    src/ui/app.cpp
    src/ui/table_layout.cpp
  )
  target_link_libraries(dbexplorer_ui PUBLIC
    dbexplorer_core
    ftxui::ftxui
    nlohmann_json::nlohmann_json
  )
  target_compile_features(dbexplorer_ui PUBLIC cxx_std_20)
  target_compile_options(dbexplorer_ui PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})

  add_executable(dbexplorer src/main.cpp)
  target_link_libraries(dbexplorer PRIVATE dbexplorer_ui)
  target_compile_options(dbexplorer PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})
endif()

# --- Tests ------------------------------------------------------------------
if(DBEXPLORER_BUILD_TESTS AND BUILD_TESTING)
  # Catch2 itself is third-party code: it compiles with the project's default
  # flags, not with -Wall -Wextra.
  add_library(dbexplorer_catch2 ${CATCH2_AMALGAMATED_DIR}/catch_amalgamated.cpp)
  target_include_directories(dbexplorer_catch2 PUBLIC ${CATCH2_AMALGAMATED_DIR})
  target_compile_features(dbexplorer_catch2 PUBLIC cxx_std_20)
  if(DBEXPLORER_SANITIZERS)
    target_compile_options(dbexplorer_catch2 PRIVATE ${DBEXPLORER_SANITIZER_FLAGS})
  endif()

  # Core-only tests: these build and run without FTXUI, which is what proves the
  # core really has no UI dependency.
  add_executable(dbexplorer_core_tests
    tests/test_main.cpp
    tests/test_sql_value.cpp
    tests/test_database_service.cpp
    tests/test_export_service.cpp
    tests/test_query_history.cpp
    tests/test_query_service.cpp
    tests/test_schema_service.cpp
    tests/test_schema_cache.cpp
    tests/test_script_scanner.cpp
    tests/test_table_data_service.cpp
    tests/test_transaction.cpp
    tests/test_sqlite_boundary.cpp
    tests/test_row_identity.cpp
    tests/test_csv_record.cpp
    tests/test_text_buffer.cpp
    tests/test_performance_budget.cpp
  )
  target_link_libraries(dbexplorer_core_tests PRIVATE dbexplorer_core dbexplorer_catch2)
  target_compile_options(dbexplorer_core_tests PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})
  add_test(NAME core_tests COMMAND dbexplorer_core_tests)

  if(DBEXPLORER_BUILD_UI)
    add_executable(dbexplorer_ui_tests
      tests/test_main.cpp
      tests/test_ui_keyboard.cpp
      tests/test_table_layout.cpp
    )
    target_link_libraries(dbexplorer_ui_tests PRIVATE dbexplorer_ui dbexplorer_catch2)
    target_compile_options(dbexplorer_ui_tests PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})
    add_test(NAME ui_tests COMMAND dbexplorer_ui_tests)

    # The command line is checked end to end: `--help` must succeed and must not
    # create anything, and bad arguments must be refused. Each check runs in its
    # own empty directory so a stray file is visible.
    set(DBEXPLORER_CLI_DIR ${CMAKE_CURRENT_BINARY_DIR}/cli)
    foreach(check help bogus missing extra)
      set(directory ${DBEXPLORER_CLI_DIR}/${check})
      add_test(NAME cli_${check}
        COMMAND ${CMAKE_COMMAND} -E env TESTDIR=${directory}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_check.sh
                $<TARGET_FILE:dbexplorer> ${check})
      set_tests_properties(cli_${check} PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    endforeach()
  endif()
endif()
