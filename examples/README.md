# Example databases

`make_demo.sh` creates a small demo database that exercises the features of
DBExplorer (types, NULLs, foreign keys, indexes, triggers, a view). Rerunning it
resets the `authors` and `books` tables and replaces the `popular_books` view in
the target database; existing data in those demo objects is discarded. Other
database objects are left alone:

```bash
./examples/make_demo.sh /tmp/demo.db
./build/dbexplorer /tmp/demo.db
```

It needs the `sqlite3` command line tool, which ships with macOS.
