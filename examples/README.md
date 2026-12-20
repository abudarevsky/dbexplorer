# Example databases

`make_demo.sh` creates a small demo database that exercises the features of
DBExplorer (types, NULLs, foreign keys, indexes, triggers, a view):

```bash
./examples/make_demo.sh /tmp/demo.db
./build/dbexplorer /tmp/demo.db
```

It needs the `sqlite3` command line tool, which ships with macOS.
