Project: DBExplorer — Modern C++ Terminal Database Browser

Act as a senior C++ engineer and software architect. Build a polished, production-quality terminal user interface (TUI) application for browsing and managing SQLite databases.

The application should feel like a lightweight terminal alternative to DBeaver, TablePlus or SQLiteStudio.

1. Technology stack
C++20
FTXUI for the terminal user interface
SQLite3 for database access
CMake for build configuration
nlohmann/json for configuration and JSON export
Catch2 for unit testing

Target platform: macOS, including Intel x86_64 Macs and Apple Silicon.

Keep the implementation portable where possible.

2. Application experience

The application should launch from the terminal:

bash
dbexplorer ~/databases/application.db


It should display a professional, responsive, keyboard-driven interface.

Main layout:

Left sidebar: database structure.
Main panel: table contents or query results.
Bottom status bar: database information and keyboard shortcuts.
Optional SQL editor panel.
Context-sensitive help.

The interface should adapt to terminal dimensions.

3. Database browser

Implement:

Open existing SQLite databases.
Create new databases.
Display database name and file path.
List tables, views, indexes and triggers.
Display table schemas.
Display column names, data types, primary keys and foreign keys.
Show row counts.
Refresh database structure.
Navigate between tables using keyboard shortcuts.

Use SQLite system tables and PRAGMA statements to inspect database metadata.

4. Table data viewer

Build an interactive data grid supporting:

Column headers.
Row numbers.
Horizontal and vertical scrolling.
Pagination.
Column width adjustment.
NULL value visualization.
Text truncation with full-value inspection.
Sorting by columns.
Filtering and searching.
Display of different SQLite data types.

Do not load entire large tables into memory. Implement LIMIT/OFFSET-based pagination or another efficient approach.

5. SQL editor

Implement an integrated SQL editor.

Features:

Execute SQL queries.
Support multiline queries.
Display query results in a grid.
Display execution time.
Display affected row count.
Query history.
Error reporting with SQLite error messages.
Support multiple SQL statements where appropriate.

Support common SQL operations:

SELECT, INSERT, UPDATE, DELETE, CREATE, ALTER, DROP, PRAGMA and EXPLAIN QUERY PLAN.

Use prepared statements where appropriate and handle SQLite errors safely.

6. Data editing

Implement:

Insert new rows.
Edit existing cells.
Delete selected rows.
Save changes.
Transaction management.
Commit and rollback.
Confirmation before destructive operations.

Use transactions to ensure data integrity.

7. Additional functionality

Add:

Export query results to CSV.
Export results to JSON.
Import CSV into tables.
Database integrity check.
Foreign key inspection.
Index inspection.
Table structure viewer.
Database statistics.
Query execution plan viewer.
8. Keyboard shortcuts

Provide intuitive keyboard navigation.

Suggested shortcuts:

F1: Help
F2: SQL editor
F3: Table structure
F4: Edit selected cell
F5: Refresh
F6: Switch panels
F7: Export
F8: Query history
F10: Quit
Ctrl+F: Search
Ctrl+S: Save
Esc: Back or cancel

All shortcuts must be documented in the help screen.

9. Architecture

Use a modular architecture.

Suggested directory structure:

text
dbexplorer/
├── CMakeLists.txt
├── README.md
├── include/
│   ├── database/
│   ├── models/
│   ├── services/
│   └── ui/
├── src/
│   ├── main.cpp
│   ├── database/
│   ├── services/
│   └── ui/
├── tests/
└── examples/


Separate the following responsibilities:

Database connection management.
Schema inspection.
Query execution.
Data editing.
Export/import.
Application state.
Terminal UI components.

Keep database logic independent of FTXUI.

Design a database abstraction interface so additional database backends, such as PostgreSQL and MySQL, could be introduced in the future. Do not implement those backends yet.

10. Quality requirements
Use modern C++20 practices.
Use RAII and smart pointers.
Avoid global mutable state.
Handle exceptions and SQLite errors properly.
Avoid unnecessary dependencies.
Keep functions small and focused.
Write meaningful comments.
Include unit tests for database operations.
Ensure no memory leaks.
Handle terminal resizing.
Handle Unicode text correctly where practical.
Never silently discard user changes.
11. Visual design

The application should look like a professional developer tool.

Design characteristics:

Dark terminal theme.
Subtle borders.
Clear visual hierarchy.
Highlighted selected rows.
Distinct colors for NULL, numbers, strings and errors.
Compact information density.
Consistent keyboard navigation.
No unnecessary animations.

Prioritize usability and information density over decoration.

12. Development strategy

Build incrementally.

Phase 1:

CMake project.
SQLite connection.
Basic FTXUI application.
Database sidebar.
Table listing.
Basic data viewer.

Phase 2:

Pagination.
Sorting.
Filtering.
Schema inspection.

Phase 3:

SQL editor.
Query execution.
Query results.
Query history.

Phase 4:

Data editing.
Transactions.
CSV and JSON export.

Phase 5:

Polish UI.
Testing.
Documentation.
Performance improvements.
13. Important implementation instructions

Do not generate a huge collection of incomplete source files.

Implement one working milestone at a time.

For each milestone:

Explain the architecture briefly.
Implement the complete source code.
Ensure the project compiles.
Provide exact build commands.
Run or describe relevant tests.
Fix compilation and runtime problems before moving forward.

Start by implementing Phase 1 as a complete, compilable application.

The first deliverable must allow me to open a SQLite database, browse its tables, select a table and inspect its contents directly in the terminal.

The result should be a real working application, not a mockup or a demonstration of static UI screens.