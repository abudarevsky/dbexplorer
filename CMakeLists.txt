cmake_minimum_required(VERSION 3.20)

project(dbexplorer
  VERSION 0.1.0
  DESCRIPTION "Terminal database browser for SQLite"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# --- Dependencies -----------------------------------------------------------
find_package(SQLite3 REQUIRED)          # provides SQLite::SQLite3
find_package(ftxui REQUIRED)            # provides ftxui::ftxui (component/dom/screen)
find_package(nlohmann_json REQUIRED)    # provides nlohmann_json::nlohmann_json

# Catch2 is vendored as an amalgamation in third_party/catch2 so the project
# builds without a system package; see third_party/catch2/README.md.
set(CATCH2_AMALGAMATED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/catch2)

# --- Core library (no UI dependency) ---------------------------------------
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

# --- Application ------------------------------------------------------------
# The UI is a library of its own so the keyboard routing can be tested without a
# terminal: the tests drive the same dispatch the screen loop uses.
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

add_executable(dbexplorer src/main.cpp)
target_link_libraries(dbexplorer PRIVATE dbexplorer_ui)

# --- Tests ------------------------------------------------------------------
enable_testing()

add_executable(dbexplorer_tests
  tests/test_main.cpp
  tests/test_sql_value.cpp
  tests/test_query_history.cpp
  tests/test_data_editor.cpp
  tests/test_database_service.cpp
  tests/test_export_service.cpp
  tests/test_query_service.cpp
  tests/test_schema_service.cpp
  tests/test_schema_cache.cpp
  tests/test_script_scanner.cpp
  tests/test_ui_keyboard.cpp
  tests/test_table_layout.cpp
  tests/test_performance_budget.cpp
  tests/test_table_data_service.cpp
  tests/test_transaction.cpp
  tests/test_sqlite_boundary.cpp
  tests/test_row_identity.cpp
  tests/test_csv_record.cpp
  tests/test_text_buffer.cpp
  ${CATCH2_AMALGAMATED_DIR}/catch_amalgamated.cpp
)
target_include_directories(dbexplorer_tests PRIVATE ${CATCH2_AMALGAMATED_DIR})
target_link_libraries(dbexplorer_tests PRIVATE dbexplorer_core dbexplorer_ui)

add_test(NAME unit COMMAND dbexplorer_tests)
