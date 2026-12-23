#!/bin/bash
# Creates a small SQLite database used to try DBExplorer.
set -euo pipefail

target="${1:-/tmp/dbexplorer_demo.db}"

sqlite3 -bail "$target" <<'SQL'
PRAGMA foreign_keys = ON;

-- Rebuild the demo objects so rerunning this script resets the sample data.
DROP VIEW IF EXISTS popular_books;
DROP TABLE IF EXISTS books;
DROP TABLE IF EXISTS authors;

CREATE TABLE authors (
  id INTEGER PRIMARY KEY,
  name TEXT NOT NULL,
  country TEXT
);

CREATE TABLE books (
  id INTEGER PRIMARY KEY,
  title TEXT NOT NULL,
  author_id INTEGER NOT NULL REFERENCES authors(id) ON DELETE CASCADE,
  pages INTEGER,
  rating REAL
);

CREATE INDEX idx_books_author ON books(author_id);

CREATE VIEW popular_books AS
  SELECT title, pages, rating FROM books WHERE rating >= 4.0;

CREATE TRIGGER touch_author AFTER UPDATE OF name ON authors
BEGIN
  UPDATE books SET rating = rating WHERE author_id = NEW.id;
END;

INSERT INTO authors (name, country) VALUES
  ('Ada Lovelace', 'United Kingdom'),
  ('Ursula K. Le Guin', 'United States'),
  ('Italo Calvino', NULL);

INSERT INTO books (title, author_id, pages, rating) VALUES
  ("Notes on the Analytical Engine", 1, 77, 4.5),
  ('The Dispossessed', 2, 341, 4.4),
  ('Invisible Cities', 3, 165, NULL),
  ('If on a winter''s night a traveler', 3, 309, 4.2);
SQL

echo "Created $target"
