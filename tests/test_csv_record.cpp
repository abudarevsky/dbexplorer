#include <sstream>
#include <string>
#include <vector>

#include "catch_amalgamated.hpp"

#include "dbexplorer/services/csv_record.hpp"

namespace {
using dbexplorer::services::CsvError;
using dbexplorer::services::CsvReadOptions;
using dbexplorer::services::CsvRecord;
using dbexplorer::services::CsvRecordReader;

std::vector<std::vector<std::string>> read_all(const std::string& text,
                                               CsvReadOptions options = {}) {
  std::istringstream input(text);
  CsvRecordReader reader{input, options};
  std::vector<std::vector<std::string>> records;
  CsvRecord record;
  while (reader.next(record)) records.push_back(record.fields);
  return records;
}

}  // namespace

TEST_CASE("The reader splits records on CRLF and LF", "[csv]") {
  const auto records = read_all("a,b\r\n1,2\n3,4");
  REQUIRE(records.size() == 3);
  REQUIRE(records[0] == std::vector<std::string>{"a", "b"});
  REQUIRE(records[1] == std::vector<std::string>{"1", "2"});
  // A final record without a newline is still a record.
  REQUIRE(records[2] == std::vector<std::string>{"3", "4"});
}

TEST_CASE("A quoted field may contain a newline", "[csv]") {
  const std::string text = std::string{"name,note\nada,\"line one\nline two\"\n"};
  const auto records = read_all(text);
  REQUIRE(records.size() == 2);
  REQUIRE(records[1].size() == 2);
  REQUIRE(records[1][1] == "line one\nline two");
}

TEST_CASE("Doubled quotes become one quote", "[csv]") {
  const auto records = read_all(R"(a,"say ""hi""",c)");
  REQUIRE(records.size() == 1);
  REQUIRE(records[0] == std::vector<std::string>{"a", "say \"hi\"", "c"});
}

TEST_CASE("Blank lines are skipped", "[csv]") {
  const auto records = read_all("a,b\n\n\nc,d\n");
  REQUIRE(records.size() == 2);
  REQUIRE(records[1] == std::vector<std::string>{"c", "d"});
}

TEST_CASE("Malformed quoting is rejected with a position", "[csv]") {
  {
    std::istringstream input("a,\"b\"c\n");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
  {
    // Text after a closing quote is malformed.
    std::istringstream input(R"(a,"b"x,c)");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
  {
    // A quote in the middle of an unquoted field is malformed.
    std::istringstream input("a,b\"c,d\n");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
  {
    // An unterminated quoted field runs into the end of the file.
    std::istringstream input("a,\"unterminated\n");
    CsvRecordReader reader{input};
    CsvRecord record;
    REQUIRE_THROWS_AS(reader.next(record), CsvError);
  }
}

TEST_CASE("Oversized records and fields are bounded", "[csv]") {
  CsvReadOptions options;
  options.max_field_bytes = 16;
  REQUIRE_THROWS_AS(read_all("a," + std::string(64, 'x') + "\n", options), CsvError);
  options.max_field_bytes = 1024;
  options.max_record_bytes = 32;
  REQUIRE_THROWS_AS(read_all(std::string(64, 'x') + ",b\n", options), CsvError);
}

TEST_CASE("Empty fields stay distinct from missing fields", "[csv]") {
  const auto records = read_all("a,,b\n,\n");
  REQUIRE(records.size() == 2);
  REQUIRE(records[0] == std::vector<std::string>{"a", "", "b"});
  REQUIRE(records[1] == std::vector<std::string>{"", ""});
}

TEST_CASE("A read failure is not reported as end of file", "[csv]") {
  std::istringstream input("a,b\nc,d\n");
  CsvRecordReader reader{input};
  CsvRecord record;
  REQUIRE(reader.next(record));

  // A stream in a failed state means "the read broke", never "the file ended".
  input.setstate(std::ios_base::badbit);
  bool threw = false;
  try {
    reader.next(record);
  } catch (const CsvError& error) {
    threw = true;
    REQUIRE(error.kind() == CsvError::Kind::ReadFailure);
  }
  REQUIRE(threw);
}
