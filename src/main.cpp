#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/ui/app.hpp"

namespace {

// Everything the program needs to know before it touches a database. Parsing is
// kept separate from running so `--help` can be answered without opening, or
// creating, any file.
struct CommandLineOptions {
  std::filesystem::path database;
  bool read_only = false;
};

enum class ParseOutcome { Ok, ShowHelp, UsageError };

void print_usage(std::ostream& output, const char* program) {
  output << "Usage: " << program << " <database.db> [options]\n"
         << "\n"
         << "Opens a SQLite database in a terminal browser UI.\n"
         << "\n"
         << "Options:\n"
         << "  -r, --readonly, --read-only   Open the database read-only.\n"
         << "  -h, --help                    Show this text and exit.\n"
         << "  --                            Treat everything after it as a file name.\n"
         << "\n"
         << "The database file is created when it does not exist yet; use\n"
         << "--readonly to guarantee that nothing is written.\n";
}

ParseOutcome parse_arguments(int argc, char* argv[], CommandLineOptions& options,
                             std::string& error) {
  std::vector<std::string> positional;
  bool only_options_done = false;

  for (int i = 1; i < argc; ++i) {
    const std::string argument{argv[i]};
    if (only_options_done || argument.empty() || argument[0] != '-') {
      positional.push_back(argument);
      continue;
    }
    if (argument == "--") {
      only_options_done = true;
      continue;
    }
    if (argument == "-h" || argument == "--help") return ParseOutcome::ShowHelp;
    if (argument == "-r" || argument == "--readonly" || argument == "--read-only") {
      options.read_only = true;
      continue;
    }
    error = "Unknown option: " + argument;
    return ParseOutcome::UsageError;
  }

  if (positional.empty()) {
    error = "No database file given.";
    return ParseOutcome::UsageError;
  }
  if (positional.size() > 1) {
    error = "Only one database file can be opened at a time; extra arguments: " + positional[1];
    return ParseOutcome::UsageError;
  }
  options.database = positional.front();
  return ParseOutcome::Ok;
}

}  // namespace

int main(int argc, char* argv[]) {
  const char* program = argc > 0 ? argv[0] : "dbexplorer";
  CommandLineOptions options;
  std::string error;

  // Arguments are resolved before any database is opened: a usage error or a
  // help request must not create a stray database file.
  const ParseOutcome outcome = parse_arguments(argc, argv, options, error);
  if (outcome == ParseOutcome::ShowHelp) {
    print_usage(std::cout, program);
    return 0;
  }
  if (outcome == ParseOutcome::UsageError) {
    std::cerr << error << '\n';
    print_usage(std::cerr, program);
    return 2;
  }

  try {
    dbexplorer::ui::App app{options.database, options.read_only};
    return app.run();
  } catch (const dbexplorer::database::DatabaseError& error) {
    std::cerr << "Database error: " << error.what() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << "Error: " << error.what() << '\n';
    return 1;
  }
}
