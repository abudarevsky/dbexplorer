# 3.21 is the minimum that reads the preset schema this project ships
# (`"version": 3` in CMakePresets.json); advertising a lower minimum would mean
# the documented `--preset` commands fail before the first message.
cmake_minimum_required(VERSION 3.21)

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
    # The UI was developed and verified against the 7.x component API. Outside
    # that range it may still work, but nothing here has been run against it, so
    # say so rather than implying a supported range.
    if(ftxui_VERSION VERSION_LESS 7.0.0 OR ftxui_VERSION VERSION_GREATER_EQUAL 8.0.0)
      message(WARNING
        "ftxui ${ftxui_VERSION} is outside the tested 7.x range; this project "
        "has not been verified against it")
    endif()
  else()
    message(STATUS "Found ftxui (version not reported by its package)")
  endif()
else()
  # Core-only configurations may be configured with
  # CMAKE_DISABLE_FIND_PACKAGE_ftxui=TRUE so FTXUI discovery is disabled rather
  # than merely skipped (the CI core-only job does this). Reading the variable
  # here keeps CMake from reporting it as an unused manually-specified
  # variable and records the intent in the configure log.
  if(CMAKE_DISABLE_FIND_PACKAGE_ftxui)
    message(STATUS
      "FTXUI discovery disabled for this core-only configuration "
      "(CMAKE_DISABLE_FIND_PACKAGE_ftxui=${CMAKE_DISABLE_FIND_PACKAGE_ftxui})")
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
  src/database/prepared_statement.cpp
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
    src/ui/app_background.cpp
    src/ui/app_editor_session.cpp
    src/ui/app_keys.cpp
    src/ui/app_render_editor.cpp
    src/ui/app_render_frame.cpp
    src/ui/app_render_grid.cpp
    src/ui/app_render_modals.cpp
    src/ui/app_render_views.cpp
    src/ui/background_worker.cpp
    src/ui/frame_renderer.cpp
    src/ui/render_probe.cpp
    src/ui/signal_watcher.cpp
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
    tests/test_data_editor.cpp
    tests/test_text_buffer.cpp
    tests/test_performance_budget.cpp
    tests/test_export_faults.cpp
    # The replacement `operator new` the allocation-fault tests arm; it forwards
    # to malloc while unarmed, so every other test is unaffected.
    tests/allocation_fault.cpp
  )
  target_link_libraries(dbexplorer_core_tests PRIVATE dbexplorer_core dbexplorer_catch2)
  target_compile_options(dbexplorer_core_tests PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})
  add_test(NAME core_tests COMMAND dbexplorer_core_tests)

  # A real second process for the interprocess history tests (T10). It is built
  # with the core tests, not with the UI: the lock it exercises has nothing to do
  # with FTXUI, so a core-only build gets the same coverage.
  add_executable(dbexplorer_history_writer tests/history_process_helper.cpp)
  target_link_libraries(dbexplorer_history_writer PRIVATE dbexplorer_core)
  target_compile_options(dbexplorer_history_writer PRIVATE ${DBEXPLORER_WARNINGS}
                         ${DBEXPLORER_SANITIZER_FLAGS})
  if(DBEXPLORER_SANITIZERS)
    target_link_options(dbexplorer_history_writer PRIVATE ${DBEXPLORER_SANITIZER_FLAGS})
  endif()

  # The test binary needs the helper to exist and needs to know where it is, so
  # the dependency and its location are both part of the test target.
  add_dependencies(dbexplorer_core_tests dbexplorer_history_writer)
  target_compile_definitions(dbexplorer_core_tests PRIVATE
    DBEXPLORER_HISTORY_PROCESS_HELPER="$<TARGET_FILE:dbexplorer_history_writer>")

  # One CTest entry per scenario, so a failure names the behaviour that broke and
  # `ctest -L process` runs exactly these. They also run in the normal unfiltered
  # CTest run because they are part of `dbexplorer_core_tests`.
  set(dbexplorer_process_tests
    history_process_overlap
      "Two independent processes append and save the same history at once"
    history_process_second_ordering
      "A statement recorded in a later second wins its place"
    history_process_stale_save
      "A stale instance's save keeps the statements of the newer process"
    history_process_lock_serializes
      "One process waits for the lock another process holds"
    history_process_stale_recovery
      "A stale instance recovers a file another process corrupted")

  function(dbexplorer_register_process_tests)
    set(items ${ARGN})
    list(LENGTH items count)
    math(EXPR last "${count} - 1")
    foreach(position RANGE 0 ${last} 2)
      math(EXPR name_position "${position} + 1")
      list(GET items ${position} process_name)
      list(GET items ${name_position} process_case)
      add_test(NAME ${process_name} COMMAND dbexplorer_core_tests "${process_case}")
      set_tests_properties(${process_name} PROPERTIES
        LABELS "process"
        TIMEOUT 120
        RUN_SERIAL TRUE)
    endforeach()
  endfunction()

  dbexplorer_register_process_tests(${dbexplorer_process_tests})

  # Deterministic I/O fault injections (T07). One CTest entry per scenario, so a
  # failure names the operation that was refused, and `ctest -L fault` runs
  # exactly these. They also run in the normal unfiltered CTest run because they
  # are part of `dbexplorer_core_tests`; the entries below only make a single
  # scenario selectable and reportable by name.
  set(dbexplorer_fault_tests
    export_fault_fdopen
      "Fault injection: fdopen failure removes the temporary it created"
    export_fault_write
      "Fault injection: write failure removes the temporary and leaves the target"
    export_fault_flush
      "Fault injection: flush failure removes the temporary and leaves the target"
    export_fault_close
      "Fault injection: close failure removes the temporary and leaves the target"
    export_fault_publish
      "Fault injection: publication failure leaves the target untouched"
    export_fault_cleanup_after_publish
      "Fault injection: a refused cleanup after publication is reported truthfully"
    export_fault_cleanup_on_error
      "Fault injection: a refused cleanup on the failure path names the retained file"
    export_fault_inert_control
      "Fault injection: an inert seam still publishes and leaves no debris")
  # The same for the query-history persistence cycle (T09): every refused step of
  # the locked read-merge-validate-write cycle gets its own entry, so a failure
  # names the operation the cycle stopped at.
  set(dbexplorer_history_fault_tests
    history_fault_refused_lock
      "Fault injection: a refused lock publishes nothing and keeps the statement"
    history_fault_refused_recovery
      "Fault injection: a refused recovery rename leaves the original in place"
    history_fault_refused_write
      "Fault injection: a refused write leaves the published file untouched"
    history_fault_interrupted_write
      "Fault injection: an interrupted write releases the lock and the file"
    history_fault_refused_cleanup
      "Fault injection: a refused cleanup after a failed write names the file")

  # Pairs of (CTest entry name, Catch2 test case name), registered the same way for
  # both groups.
  function(dbexplorer_register_fault_tests)
    set(items ${ARGN})
    list(LENGTH items count)
    math(EXPR last "${count} - 1")
    foreach(position RANGE 0 ${last} 2)
      math(EXPR name_position "${position} + 1")
      list(GET items ${position} fault_name)
      list(GET items ${name_position} fault_case)
      add_test(NAME ${fault_name} COMMAND dbexplorer_core_tests "${fault_case}")
      set_tests_properties(${fault_name} PROPERTIES LABELS "fault" TIMEOUT 120)
    endforeach()
  endfunction()

  dbexplorer_register_fault_tests(${dbexplorer_fault_tests})
  dbexplorer_register_fault_tests(${dbexplorer_history_fault_tests})

  if(DBEXPLORER_BUILD_UI)
    add_executable(dbexplorer_ui_tests
      tests/test_main.cpp
      tests/test_ui_background.cpp
      tests/test_ui_cancel_midflight.cpp
      tests/test_ui_widths.cpp
      tests/test_ui_budget.cpp
      tests/test_ui_keyboard.cpp
      tests/test_ui_render.cpp
      tests/test_table_layout.cpp
    )
    target_link_libraries(dbexplorer_ui_tests PRIVATE dbexplorer_ui dbexplorer_catch2)
    target_compile_options(dbexplorer_ui_tests PRIVATE ${DBEXPLORER_WARNINGS} ${DBEXPLORER_SANITIZER_FLAGS})
    add_test(NAME ui_tests COMMAND dbexplorer_ui_tests)
    # The T18 background-ownership suite, also visible on its own so its
    # cancellation and shutdown results are separable from the keyboard suite.
    add_test(NAME ui_background_tests COMMAND dbexplorer_ui_tests "[background]")
    add_test(NAME ui_widths_tests COMMAND dbexplorer_ui_tests "[widths]")
    add_test(NAME ui_budget_tests COMMAND dbexplorer_ui_tests "[budget]")
    # The mid-flight cancellation regressions on their own entry as well: they
    # are the ones that prove an interruption reached a running statement, so
    # their result has to be visible separately from the whole background suite.
    add_test(NAME ui_cancel_midflight_tests
      COMMAND dbexplorer_ui_tests "[midflight]")
    set_tests_properties(ui_cancel_midflight_tests PROPERTIES LABELS "cancel")

    # A real terminal driver. The keyboard tests call `App::press()`, which cannot
    # show whether the real screen loop survives a Ctrl+C, so these checks run the
    # actual executable on an actual pseudo-terminal and assert that it is still
    # alive and unanswered while the question is open. They are labelled `pty`.
    #
    # The driver is only built where `forkpty` really exists: the probe links the
    # library that provides it on each platform, so "unavailable" means unavailable
    # rather than "not found without libutil".
    include(CheckCXXSourceCompiles)
    set(pty_probe "int main(){int m;pid_t p=forkpty(&m,nullptr,nullptr,nullptr);(void)p;(void)m;return 0;}")
    # `util` carries forkpty on Linux and is a stub (or absent) on macOS.
    if(NOT APPLE)
      set(DBEXPLORER_PTY_LIBRARIES util)
      set(pty_probe_libraries util)
    else()
      set(DBEXPLORER_PTY_LIBRARIES "")
      set(pty_probe_libraries "")
    endif()
    set(CMAKE_REQUIRED_LIBRARIES ${pty_probe_libraries})
    check_cxx_source_compiles("#include <pty.h>\n${pty_probe}" DBEXPLORER_FORKPTY_IN_PTY_H)
    check_cxx_source_compiles("#include <util.h>\n${pty_probe}" DBEXPLORER_FORKPTY_IN_UTIL_H)
    set(CMAKE_REQUIRED_LIBRARIES "")
    set(DBEXPLORER_HAS_FORKPTY ${DBEXPLORER_FORKPTY_IN_PTY_H})
    if(DBEXPLORER_FORKPTY_IN_UTIL_H)
      set(DBEXPLORER_HAS_FORKPTY ON)
    endif()

    if(DBEXPLORER_HAS_FORKPTY)
      add_executable(dbexplorer_pty_driver tests/pty_driver.cpp)
      target_link_libraries(dbexplorer_pty_driver PRIVATE SQLite::SQLite3 ${DBEXPLORER_PTY_LIBRARIES})
      target_compile_options(dbexplorer_pty_driver PRIVATE ${DBEXPLORER_WARNINGS}
                             ${DBEXPLORER_SANITIZER_FLAGS})
      if(DBEXPLORER_SANITIZERS)
        # The sanitizer flags are compile flags *and* link flags: applying only the
        # former produces a driver that fails to link with undefined ASan/UBSan
        # symbols, which would break the sanitizer gate.
        target_link_options(dbexplorer_pty_driver PRIVATE ${DBEXPLORER_SANITIZER_FLAGS})
      endif()

      # Each scenario is one CTest entry so a failure names the behaviour that
      # broke, and `ctest -L pty` runs exactly these. Everything past the five
      # positional arguments is passed to the driver unchanged (`--query`,
      # `--expect`, `--check`, ...); it must therefore contain no semicolons.
      # Each run gets a private directory. Keep the filename short so the
      # 100-column status bar has room for the error under test.
      function(dbexplorer_add_pty_test name width height setup_sql steps)
        add_test(NAME ${name}
          COMMAND dbexplorer_pty_driver
                  --app $<TARGET_FILE:dbexplorer>
                  --workdir ${CMAKE_CURRENT_BINARY_DIR}/pty
                  --database test.db
                  --width ${width}
                  --height ${height}
                  --steps "${steps}"
                  --setup "${setup_sql}"
                  ${ARGN})
        set_tests_properties(${name} PROPERTIES
          LABELS "pty"
          TIMEOUT 120
          RUN_SERIAL TRUE)
      endfunction()

      # --- the real loop, with unsaved grid work -------------------------
      # The keyboard tests call `App::press()`; these run the executable on a real
      # terminal, type into it and assert what is on the screen and in the file.
      # `alive:2000` is an observation window, not a poll: the delayed loop exit
      # these catch happens about a second after the key.

      dbexplorer_add_pty_test(pty_ctrl_c_keeps_pending_work 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|key:ctrlc|wait:y = yes|alive:2000|send:n|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1" --check integrity
        --check journal-absent --check writer-lock)

      # The pending edit must still be there when the answer arrives: `n` discards
      # the prompt *and* the work, so the row count proves which one happened.
      dbexplorer_add_pty_test(pty_quit_discards_pending_work 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|key:ctrlc|wait:y = yes|alive:1500|send:n|exited"
        --query "SELECT v FROM t WHERE id = 1" --expect "a" --check integrity)

      dbexplorer_add_pty_test(pty_quit_commits_pending_work 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|key:ctrlc|wait:y = yes|alive:1500|send:y|exited"
        --query "SELECT COUNT(*) FROM t" --expect "2" --check integrity
        --check journal-absent --check writer-lock)

      # Escape cancels the question and keeps both the session and the pending
      # edit. That is only proven by answering the question a second time and
      # committing: if Escape had silently dropped the work, the count would stay
      # at the fixture value.
      dbexplorer_add_pty_test(pty_escape_keeps_pending_work 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|key:ctrlc|wait:y = yes|alive:1000|key:esc|alive:1000|key:ctrlc|wait:y = yes|send:y|exited"
        --query "SELECT COUNT(*) FROM t" --expect "2" --check integrity)

      # --- quitting with the quit key ------------------------------------
      dbexplorer_add_pty_test(pty_f10_quits_a_clean_session 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|key:f10|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1")

      dbexplorer_add_pty_test(pty_q_quits_the_structure_panel 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|key:f6|wait:Object list focused|key:q|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1")

      # A delivered SIGINT on a live terminal is a different path from the key
      # byte: it must reach the same guarded question, not end the session.
      dbexplorer_add_pty_test(pty_delivered_sigint_asks_before_exiting 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|signal:INT|wait:y = yes|alive:2000|send:n|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1" --check integrity)

      # A delivered SIGHUP with the master still open is not terminal loss: it
      # must reach the same guarded question as SIGINT, the pending work must
      # survive the signal, and `y` must commit it. This is distinct from the
      # `eof` scenarios below, where the master is really closed and the loss
      # policy applies.
      dbexplorer_add_pty_test(pty_delivered_sighup_asks_before_exiting 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|signal:HUP|wait:y = yes|alive:1500|send:y|exited"
        --query "SELECT COUNT(*) FROM t" --expect "2" --check integrity
        --check journal-absent --check writer-lock)

      # --- the SQL view ---------------------------------------------------
      # Ctrl+S leaves no pending work. Run the same script again to prove the
      # session is usable, then save that second transaction at the quit prompt.
      dbexplorer_add_pty_test(pty_sql_view_saves_without_exiting 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t (v) VALUES ('x');|key:ctrle|wait:rows changed|key:ctrls|wait:Committed the open SQL transaction|alive:1500|key:ctrle|wait:rows changed|key:ctrlc|wait:y = yes|alive:1500|send:y|exited"
        --query "SELECT COUNT(*) FROM t WHERE v = 'x'" --expect "2" --check integrity
        --check journal-absent --check writer-lock)

      dbexplorer_add_pty_test(pty_quit_open_transaction_discards 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (1, 'x');|key:ctrle|wait:rows changed|key:f2|wait:DATABASE OBJECTS|key:ctrlc|wait:y = yes|alive:1500|send:n|exited"
        --query "SELECT COUNT(*) FROM t" --expect "0" --check integrity)

      dbexplorer_add_pty_test(pty_quit_open_transaction_commits 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (1, 'x');|key:ctrle|wait:rows changed|key:f2|wait:DATABASE OBJECTS|key:ctrlc|wait:y = yes|alive:1500|send:y|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1" --check integrity)

      # Escape leaves the SQL view with its transaction open, and the quit that
      # follows still asks about it: the session was not lost on the way out.
      dbexplorer_add_pty_test(pty_sql_escape_keeps_transaction_open 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (1, 'x');|key:ctrle|wait:rows changed|key:esc|wait:DATABASE OBJECTS|key:ctrlc|wait:y = yes|send:n|exited"
        --query "SELECT COUNT(*) FROM t" --expect "0" --check integrity)

      # Escape cancels the question, not the transaction. Re-quit and commit
      # the original row to distinguish preservation from silent rollback.
      dbexplorer_add_pty_test(pty_sql_quit_prompt_escape_then_commit 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (1, 'x');|key:ctrle|wait:rows changed|key:ctrlc|wait:y = yes|alive:1500|key:esc|wait:Quit cancelled|alive:1000|key:ctrlc|wait:y = yes|alive:1500|send:y|exited"
        --query "SELECT v FROM t WHERE id = 1" --expect "x" --check integrity
        --check journal-absent --check writer-lock)

      # Refusal of the quit answer itself must cancel exit. The second prompt
      # confirms the transaction is still open; only then explicitly discard.
      dbexplorer_add_pty_test(pty_quit_prompt_save_fails_deferred_fk 100 30
        "CREATE TABLE parent (id INTEGER PRIMARY KEY); CREATE TABLE child (id INTEGER PRIMARY KEY, parent_id INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED);"
        "wait:DATABASE OBJECTS|key:f2|send:PRAGMA foreign_keys = ON; BEGIN; INSERT INTO child (id, parent_id) VALUES (1, 99);|key:ctrle|wait:rows changed|key:ctrlc|wait:y = yes|alive:1500|send:y|wait:Commit failed: FOREIGN KEY constraint failed|alive:1500|key:ctrlc|wait:y = yes|alive:1500|send:n|exited"
        --query "SELECT COUNT(*) FROM child" --expect "0" --check integrity
        --check journal-absent --check writer-lock)

      # A second connection holds a shared lock through the first quit-save.
      # Wait for the reader to exit before retrying and committing the same row.
      dbexplorer_add_pty_test(pty_quit_prompt_save_fails_busy 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (2, 'b');|key:ctrle|wait:rows changed|key:ctrlc|wait:y = yes|alive:1500|hold:BEGIN; SELECT COUNT(*) FROM t;,6000|send:y|wait:Commit failed: database is locked|alive:1500|released|key:ctrlc|wait:y = yes|alive:1500|send:y|exited"
        --query "SELECT v FROM t WHERE id = 2" --expect "b" --check integrity
        --query "SELECT v FROM t WHERE id = 1" --expect "a" --check journal-absent
        --check writer-lock)

      # A COMMIT the backend refuses must leave the transaction open and keep the
      # session alive. Deferred foreign keys are refused at COMMIT time by design.
      # The refusal is asserted twice: the backend's error is on screen, and the
      # quit question that follows only appears because the transaction is still
      # open -- the app did not silently discard it.
      dbexplorer_add_pty_test(pty_deferred_foreign_key_refuses_commit 100 30
        "CREATE TABLE parent (id INTEGER PRIMARY KEY); CREATE TABLE child (id INTEGER PRIMARY KEY, parent_id INTEGER REFERENCES parent(id) DEFERRABLE INITIALLY DEFERRED);"
        "wait:DATABASE OBJECTS|key:f2|send:PRAGMA foreign_keys = ON; BEGIN; INSERT INTO child (id, parent_id) VALUES (1, 99); COMMIT;|key:ctrle|wait:FOREIGN KEY constraint failed|alive:1500|key:f2|key:ctrlc|wait:y = yes|send:n|exited"
        --query "SELECT COUNT(*) FROM child" --expect "0" --check integrity
        --check journal-absent --check writer-lock)

      # The same refusal from a lock another process really holds. The holder only
      # reads, so it takes a shared lock: the application's write still succeeds,
      # and only its COMMIT -- which needs the exclusive lock -- is refused. The
      # driver starts the holder and waits for it to announce the lock, so the
      # failure is not a race that may or may not happen.
      dbexplorer_add_pty_test(pty_busy_commit_refuses_and_keeps_session 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (2, 'b');|key:ctrle|wait:rows changed|hold:BEGIN; SELECT COUNT(*) FROM t;,8000|key:ctrls|wait:Commit failed|alive:1500|key:f2|key:ctrlc|wait:y = yes|send:n|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1" --check integrity
        --query "SELECT v FROM t WHERE id = 1" --expect "a" --check journal-absent
        --check writer-lock)

      # With nothing pending, the quit is granted at once: the guard must not nag
      # a session that has no unsaved work, and the loop really does end through
      # the exit path rather than being torn down.
      dbexplorer_add_pty_test(pty_clean_quit_is_granted_at_once 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|key:ctrlc|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1")

      # --- the terminal is gone --------------------------------------------
      # Defined policy, asserted rather than assumed. When the master end closes,
      # the process can no longer draw or be answered, so it ends and the session
      # is released: nothing partial is written, no write lock survives and the
      # pre-edit values are exactly what the fixture put there. Documented in
      # docs/development.md.
      dbexplorer_add_pty_test(pty_terminal_loss_leaves_database_consistent 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|send:n|wait:New row added|eof|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1"
        --query "SELECT v FROM t WHERE id = 1" --expect "a"
        --check integrity --check journal-absent --check writer-lock)

      dbexplorer_add_pty_test(pty_terminal_loss_rolls_back_open_transaction 100 30
        "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'a');"
        "wait:DATABASE OBJECTS|key:f2|send:BEGIN; INSERT INTO t VALUES (2, 'b');|key:ctrle|wait:rows changed|eof|exited"
        --query "SELECT COUNT(*) FROM t" --expect "1"
        --query "SELECT v FROM t WHERE id = 1" --expect "a"
        --check integrity --check journal-absent --check writer-lock)

      # --- the measured RSS budget -----------------------------------------
      # T18 milestone 4: the real executable on the 1M-row fixture at 100x30,
      # retaining a full query result and paging through it. The child's peak
      # RSS is read through rusage after the run; the 250 MiB threshold was
      # recorded for the release preset, so it is enforced there and only
      # reported in the other presets (the instrumented builds are not what the
      # recorded number describes).
      set(pty_budget_setup
        "CREATE TABLE big (id INTEGER PRIMARY KEY, payload TEXT); INSERT INTO big(id, payload) WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 1000000) SELECT n, hex(randomblob(100)) FROM s;")
      set(pty_budget_steps
        "wait:DATABASE OBJECTS|key:f2|send:SELECT id, payload FROM big LIMIT 20000|key:ctrle|wait:rows returned|key:f6")
      foreach (_i RANGE 1 20)
        string(APPEND pty_budget_steps "|key:pagedown")
      endforeach()
      foreach (_i RANGE 1 10)
        string(APPEND pty_budget_steps "|key:down")
      endforeach()
      string(APPEND pty_budget_steps "|key:f10|exited")
      if(CMAKE_BUILD_TYPE STREQUAL "Release")
        dbexplorer_add_pty_test(pty_budget_rss_million_rows 100 30
          "${pty_budget_setup}" "${pty_budget_steps}" --peak-rss-budget-mib 250)
      else()
        dbexplorer_add_pty_test(pty_budget_rss_million_rows 100 30
          "${pty_budget_setup}" "${pty_budget_steps}" --peak-rss-report)
      endif()

      # --- the driver's own endpoints --------------------------------------
      # Negative controls. Each of these runs a program that is *not* the real
      # application and asserts that the driver refuses to call it a success: a
      # driver that accepted anything would make every scenario above worthless.
      set(pty_negative_dir ${CMAKE_CURRENT_BINARY_DIR}/pty-negative)
      file(MAKE_DIRECTORY ${pty_negative_dir})
      file(WRITE ${pty_negative_dir}/fake_quits_42.sh
        "#!/bin/sh\nprintf 'DATABASE OBJECTS\\n'\nsleep 0.2\nexit 42\n")
      file(WRITE ${pty_negative_dir}/fake_crashes.sh
        "#!/bin/sh\nprintf 'DATABASE OBJECTS\\n'\nsleep 0.2\nkill -SEGV $$\nsleep 1\n")
      file(WRITE ${pty_negative_dir}/fake_never_draws.sh
        "#!/bin/sh\nsleep 5\n")
      # One pre-input frame larger than a driver read. No output after z.
      file(WRITE ${pty_negative_dir}/fake_stale_before_key.sh [=[#!/bin/sh
set -eu
stty raw -echo
printf 'READY%07000dSTALE' 0
key=$(dd bs=1 count=1 2>/dev/null)
test "$key" = z
]=])
      foreach(fake fake_quits_42.sh fake_crashes.sh fake_never_draws.sh
                  fake_stale_before_key.sh)
        execute_process(COMMAND chmod +x ${pty_negative_dir}/${fake})
      endforeach()
      # A program that exits 42 is a failure even though it did terminate.
      add_test(NAME pty_driver_rejects_nonzero_exit
        COMMAND dbexplorer_pty_driver --app ${pty_negative_dir}/fake_quits_42.sh
                --workdir ${CMAKE_CURRENT_BINARY_DIR}/pty --database negative.db
                --steps "wait:DATABASE OBJECTS|exited")
      set_tests_properties(pty_driver_rejects_nonzero_exit PROPERTIES
        LABELS "pty" TIMEOUT 60 RUN_SERIAL TRUE WILL_FAIL TRUE)
      # A program that dies from a signal is a failure too, not "it terminated".
      add_test(NAME pty_driver_rejects_signal_death
        COMMAND dbexplorer_pty_driver --app ${pty_negative_dir}/fake_crashes.sh
                --workdir ${CMAKE_CURRENT_BINARY_DIR}/pty --database negative.db
                --steps "wait:DATABASE OBJECTS|exited")
      set_tests_properties(pty_driver_rejects_signal_death PROPERTIES
        LABELS "pty" TIMEOUT 60 RUN_SERIAL TRUE WILL_FAIL TRUE)
      # A program that never draws must not satisfy a `wait:`, and an executable
      # that cannot be started must fail rather than be reported as a clean run.
      add_test(NAME pty_driver_rejects_no_output
        COMMAND dbexplorer_pty_driver --app ${pty_negative_dir}/fake_never_draws.sh
                --workdir ${CMAKE_CURRENT_BINARY_DIR}/pty --database negative.db
                --steps "wait:DATABASE OBJECTS")
      set_tests_properties(pty_driver_rejects_no_output PROPERTIES
        LABELS "pty" TIMEOUT 60 RUN_SERIAL TRUE WILL_FAIL TRUE)
      add_test(NAME pty_driver_rejects_missing_executable
        COMMAND dbexplorer_pty_driver --app ${pty_negative_dir}/does-not-exist
                --workdir ${CMAKE_CURRENT_BINARY_DIR}/pty --database negative.db
                --steps "wait:DATABASE OBJECTS")
      set_tests_properties(pty_driver_rejects_missing_executable PROPERTIES
        LABELS "pty" TIMEOUT 60 RUN_SERIAL TRUE WILL_FAIL TRUE)
      # Check the failed step as well as status: an exec or raw-mode setup
      # failure must not be mistaken for rejection of stale output.
      add_test(NAME pty_driver_rejects_stale_queued_output
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/pty_stale_check.sh
                $<TARGET_FILE:dbexplorer_pty_driver> --app ${pty_negative_dir}/fake_stale_before_key.sh
                --workdir ${CMAKE_CURRENT_BINARY_DIR}/pty --database negative.db
                --steps "wait:READY|send:z|wait:STALE|exited")
      set_tests_properties(pty_driver_rejects_stale_queued_output PROPERTIES
        LABELS "pty" TIMEOUT 60 RUN_SERIAL TRUE)

      # The key encoding is pinned here rather than trusted: the driver prints the
      # bytes it sends and this compares them with the terminfo sequences.
      add_test(NAME pty_key_encoding
        COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/pty_key_check.sh
                $<TARGET_FILE:dbexplorer_pty_driver>)
      set_tests_properties(pty_key_encoding PROPERTIES LABELS "pty" TIMEOUT 60)
    else()
      # The pty regressions are part of the acceptance gate, so a platform without
      # forkpty must not look like a green run: this entry fails loudly instead of
      # quietly disappearing. See docs/development.md for the platforms covered.
      message(WARNING
        "No forkpty on this platform: the pty regressions cannot run and the "
        "acceptance gate is not satisfied here")
      add_test(NAME pty_group_unavailable
        COMMAND ${CMAKE_COMMAND} -E echo
                "forkpty is unavailable: the pty acceptance regressions did not run")
      set_tests_properties(pty_group_unavailable PROPERTIES
        LABELS "pty" TIMEOUT 30 WILL_FAIL TRUE)
    endif()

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
