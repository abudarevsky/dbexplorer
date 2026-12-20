#include <exception>
#include <filesystem>
#include <iostream>
#include <string>

#include "dbexplorer/database/database_error.hpp"
#include "dbexplorer/ui/app.hpp"

namespace {

void print_usage(const char* program) {
  std::cerr << "Usage: " << program << " <database.db> [--readonly]\n"
            << "\nOpens a SQLite database in a terminal browser UI. The file is created\n"
            << "when it does not exist yet.\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc < 2) {
    print_usage(argv[0]);
    return 2;
  }

  std::filesystem::path path{argv[1]};
  bool read_only = false;
  for (int i = 2; i < argc; ++i) {
    const std::string argument{argv[i]};
    if (argument == "--readonly" || argument == "--read-only") {
      read_only = true;
    } else if (argument == "-h" || argument == "--help") {
      print_usage(argv[0]);
      return 0;
    } else {
      std::cerr << "Unknown option: " << argument << '\n';
      return 2;
    }
  }

  try {
    dbexplorer::ui::App app{std::move(path), read_only};
    return app.run();
  } catch (const dbexplorer::database::DatabaseError& error) {
    std::cerr << "Database error: " << error.what() << '\n';
    return 1;
  } catch (const std::exception& error) {
    std::cerr << "Error: " << error.what() << '\n';
    return 1;
  }
}
